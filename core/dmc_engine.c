/*
 * winblockcache - Core Block Caching Engine Implementation
 *
 * Implements Linux dm-cache semantics:
 *   - Writethrough, Writeback, and Passthrough operating modes
 *   - Arbitrary-offset / multi-block I/O splitting
 *   - SMQ promotion/replacement and Cleaner dirty-draining policies
 *   - Dirty-victim writeback before reuse
 *   - TRIM / Discard invalidation
 *   - Crash-safe dual-bank metadata recovery and flush barriers
 */

#include "dmc_engine.h"

struct dmc_engine {
    dmc_bdev_t *origin;
    dmc_bdev_t *cache;
    dmc_bdev_t *meta_dev;

    dmc_meta_t *meta;
    dmc_smq_t  *smq;
    dmc_mutex_t *lock;

    dmc_u32 block_size;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;

    dmc_mode_t mode;
    dmc_u32 dirty_high_watermark;
    dmc_bool sync_metadata_writes;
    dmc_bool meta_dirty;

    /* Preallocated block-sized staging buffer (protected by eng->lock) */
    dmc_u8 *scratch_block;

    dmc_stats_t stats;
};

void dmc_config_default(dmc_config_t *cfg) {
    if (!cfg) {
        return;
    }
    dmc_pal_memset(cfg, 0, sizeof(*cfg));
    cfg->block_size = DMC_DEFAULT_BLOCK_SIZE;
    cfg->mode = DMC_MODE_WRITETHROUGH;
    cfg->policy = DMC_POLICY_SMQ;
    cfg->migration_threshold = 0U;
    cfg->dirty_high_watermark = 70U;
    cfg->sequential_threshold = 16U;
    cfg->format_metadata = DMC_FALSE;
    cfg->sync_metadata_writes = DMC_FALSE;
}

static dmc_status_t flush_bdev(dmc_bdev_t *dev) {
    if (dev && dev->ops && dev->ops->flush) {
        return dev->ops->flush(dev->ctx);
    }
    return DMC_OK;
}

static dmc_status_t commit_metadata_locked(dmc_engine_t *eng, dmc_bool mark_clean) {
    dmc_status_t st;
    dmc_smq_export_hints(eng->smq, dmc_meta_hints_mut(eng->meta), eng->cache_blocks);
    st = dmc_meta_commit(eng->meta, mark_clean);
    if (st == DMC_OK) {
        eng->meta_dirty = DMC_FALSE;
        eng->stats.metadata_commits = dmc_meta_commit_count(eng->meta);
    }
    return st;
}

/*
 * Handles evicting the victim block returned by DMC_DECISION_REPLACE before
 * `cblock` is overwritten with new origin block data.
 */
static dmc_status_t prepare_replace_locked(dmc_engine_t *eng,
                                           const dmc_policy_result_t *res) {
    dmc_status_t st;

    if (res->victim_dirty) {
        /* Read dirty victim from cache and write back to origin before reuse */
        st = eng->cache->ops->read(eng->cache->ctx,
                                   (dmc_u64)res->cblock * eng->block_size,
                                   eng->scratch_block,
                                   eng->block_size);
        if (st != DMC_OK) {
            return st;
        }
        st = eng->origin->ops->write(eng->origin->ctx,
                                     res->victim_oblock * eng->block_size,
                                     eng->scratch_block,
                                     eng->block_size);
        if (st != DMC_OK) {
            return st;
        }
        st = flush_bdev(eng->origin);
        if (st != DMC_OK) {
            return st;
        }
        eng->stats.writebacks++;
    }

    eng->stats.demotions++;

    /*
     * In strict synchronous metadata mode, clear the old mapping on disk BEFORE
     * overwriting the cache block so a power loss mid-overwrite cannot cause
     * the old oblock to read newly overwritten bytes.
     */
    dmc_meta_clear_mapping(eng->meta, res->cblock);
    eng->meta_dirty = DMC_TRUE;
    if (eng->sync_metadata_writes) {
        st = commit_metadata_locked(eng, DMC_FALSE);
        if (st != DMC_OK) {
            return st;
        }
    }

    return DMC_OK;
}

/* Reverts an SMQ promote/replace if the underlying data I/O failed */
static void rollback_policy_locked(dmc_engine_t *eng,
                                   dmc_oblock_t new_oblock,
                                   const dmc_policy_result_t *res,
                                   dmc_bool victim_still_intact) {
    dmc_cblock_t freed = DMC_INVALID_CBLOCK;
    dmc_smq_remove_mapping(eng->smq, new_oblock, &freed);
    dmc_meta_clear_mapping(eng->meta, res->cblock);

    if (res->decision == DMC_DECISION_REPLACE && victim_still_intact) {
        dmc_smq_load_mapping(eng->smq, res->cblock, res->victim_oblock, res->victim_dirty, 0U);
        dmc_meta_set_mapping(eng->meta, res->cblock, res->victim_oblock, res->victim_dirty);
    }
}

static dmc_status_t writeback_batch_locked(dmc_engine_t *eng,
                                           dmc_u32 max_blocks,
                                           dmc_u32 *out_flushed) {
    dmc_u32 flushed = 0U;
    dmc_status_t st = DMC_OK;

    while (max_blocks == 0U || flushed < max_blocks) {
        dmc_cblock_t cblock = DMC_INVALID_CBLOCK;
        dmc_oblock_t oblock = DMC_INVALID_OBLOCK;

        st = dmc_smq_get_writeback_work(eng->smq, &cblock, &oblock);
        if (st == DMC_ERR_NOT_FOUND) {
            st = DMC_OK;
            break;
        }
        if (st != DMC_OK) {
            break;
        }

        st = eng->cache->ops->read(eng->cache->ctx,
                                   (dmc_u64)cblock * eng->block_size,
                                   eng->scratch_block,
                                   eng->block_size);
        if (st != DMC_OK) {
            break;
        }

        st = eng->origin->ops->write(eng->origin->ctx,
                                     oblock * eng->block_size,
                                     eng->scratch_block,
                                     eng->block_size);
        if (st != DMC_OK) {
            break;
        }

        dmc_smq_set_dirty(eng->smq, cblock, DMC_FALSE);
        dmc_meta_set_dirty(eng->meta, cblock, DMC_FALSE);
        eng->meta_dirty = DMC_TRUE;
        eng->stats.writebacks++;
        flushed++;
    }

    if (flushed > 0U) {
        dmc_status_t fl_st = flush_bdev(eng->origin);
        if (fl_st != DMC_OK && st == DMC_OK) {
            st = fl_st;
        }
        if (st == DMC_OK) {
            st = commit_metadata_locked(eng, DMC_FALSE);
        }
    }

    if (out_flushed) {
        *out_flushed = flushed;
    }
    return st;
}

static void maybe_trigger_watermark_writeback_locked(dmc_engine_t *eng) {
    dmc_u32 dirty_cnt;
    dmc_u32 dirty_pct;
    if (eng->mode != DMC_MODE_WRITEBACK || eng->dirty_high_watermark == 0U || eng->cache_blocks == 0U) {
        return;
    }
    dirty_cnt = dmc_smq_dirty_count(eng->smq);
    dirty_pct = (dmc_u32)(((dmc_u64)dirty_cnt * 100ULL) / (dmc_u64)eng->cache_blocks);
    if (dirty_pct >= eng->dirty_high_watermark) {
        /* Eagerly drain a small batch to preserve clean headroom */
        (void)writeback_batch_locked(eng, 4U, NULL);
    }
}

/* ---------- Per-block Read / Write Handlers ---------- */

static dmc_status_t read_block_locked(dmc_engine_t *eng,
                                      dmc_oblock_t oblock,
                                      dmc_u32 off,
                                      dmc_u8 *dst,
                                      dmc_u32 len) {
    dmc_policy_result_t res;
    dmc_status_t st;

    /* Tail region beyond full origin_blocks always bypasses directly to origin */
    if (oblock >= eng->origin_blocks || eng->mode == DMC_MODE_PASSTHROUGH) {
        eng->stats.read_misses++;
        return eng->origin->ops->read(eng->origin->ctx,
                                      oblock * eng->block_size + off,
                                      dst,
                                      len);
    }

    st = dmc_smq_map(eng->smq, oblock, DMC_FALSE, DMC_TRUE, DMC_FALSE, &res);
    if (st != DMC_OK) {
        return st;
    }

    switch (res.decision) {
    case DMC_DECISION_HIT:
        eng->stats.read_hits++;
        return eng->cache->ops->read(eng->cache->ctx,
                                     (dmc_u64)res.cblock * eng->block_size + off,
                                     dst,
                                     len);

    case DMC_DECISION_MISS_BYPASS:
        eng->stats.read_misses++;
        return eng->origin->ops->read(eng->origin->ctx,
                                      oblock * eng->block_size + off,
                                      dst,
                                      len);

    case DMC_DECISION_PROMOTE:
    case DMC_DECISION_REPLACE:
        eng->stats.read_misses++;
        if (res.decision == DMC_DECISION_REPLACE) {
            st = prepare_replace_locked(eng, &res);
            if (st != DMC_OK) {
                rollback_policy_locked(eng, oblock, &res, DMC_TRUE);
                return st;
            }
        }

        /* Read full block from origin into staging buffer */
        st = eng->origin->ops->read(eng->origin->ctx,
                                    oblock * eng->block_size,
                                    eng->scratch_block,
                                    eng->block_size);
        if (st != DMC_OK) {
            rollback_policy_locked(eng, oblock, &res, DMC_FALSE);
            return st;
        }

        /* Populate cache block */
        st = eng->cache->ops->write(eng->cache->ctx,
                                    (dmc_u64)res.cblock * eng->block_size,
                                    eng->scratch_block,
                                    eng->block_size);
        if (st != DMC_OK) {
            rollback_policy_locked(eng, oblock, &res, DMC_FALSE);
            /* Still satisfy the caller's read from origin data we already fetched */
            dmc_pal_memcpy(dst, eng->scratch_block + off, len);
            return DMC_OK;
        }

        dmc_meta_set_mapping(eng->meta, res.cblock, oblock, DMC_FALSE);
        eng->meta_dirty = DMC_TRUE;
        eng->stats.promotions++;

        if (eng->sync_metadata_writes) {
            st = flush_bdev(eng->cache);
            if (st == DMC_OK) {
                st = commit_metadata_locked(eng, DMC_FALSE);
            }
            if (st != DMC_OK) {
                return st;
            }
        }

        /* Copy requested slice straight from staging buffer */
        dmc_pal_memcpy(dst, eng->scratch_block + off, len);
        return DMC_OK;
    }

    return DMC_ERR_INVALID;
}

static dmc_status_t write_block_locked(dmc_engine_t *eng,
                                       dmc_oblock_t oblock,
                                       dmc_u32 off,
                                       const dmc_u8 *src,
                                       dmc_u32 len) {
    dmc_policy_result_t res;
    dmc_status_t st;
    dmc_bool full_block = (off == 0U && len == eng->block_size) ? DMC_TRUE : DMC_FALSE;

    /* Tail region beyond full origin_blocks always bypasses to origin */
    if (oblock >= eng->origin_blocks) {
        eng->stats.write_misses++;
        return eng->origin->ops->write(eng->origin->ctx,
                                       oblock * eng->block_size + off,
                                       src,
                                       len);
    }

    /* Passthrough mode: invalidate any cached copy and write straight to origin */
    if (eng->mode == DMC_MODE_PASSTHROUGH) {
        dmc_cblock_t freed = DMC_INVALID_CBLOCK;
        if (dmc_smq_remove_mapping(eng->smq, oblock, &freed) == DMC_OK) {
            dmc_meta_clear_mapping(eng->meta, freed);
            eng->meta_dirty = DMC_TRUE;
            if (eng->sync_metadata_writes) {
                (void)commit_metadata_locked(eng, DMC_FALSE);
            }
        }
        eng->stats.write_misses++;
        return eng->origin->ops->write(eng->origin->ctx,
                                       oblock * eng->block_size + off,
                                       src,
                                       len);
    }

    /* Writethrough mode */
    if (eng->mode == DMC_MODE_WRITETHROUGH) {
        st = dmc_smq_map(eng->smq, oblock, DMC_TRUE, DMC_TRUE, DMC_FALSE, &res);
        if (st != DMC_OK) {
            return st;
        }

        switch (res.decision) {
        case DMC_DECISION_HIT:
            eng->stats.write_hits++;
            st = eng->origin->ops->write(eng->origin->ctx,
                                         oblock * eng->block_size + off,
                                         src,
                                         len);
            if (st != DMC_OK) {
                return st;
            }
            st = eng->cache->ops->write(eng->cache->ctx,
                                        (dmc_u64)res.cblock * eng->block_size + off,
                                        src,
                                        len);
            if (st != DMC_OK) {
                /* Cache update failed after origin succeeded: invalidate stale cache block */
                dmc_cblock_t freed = DMC_INVALID_CBLOCK;
                dmc_smq_remove_mapping(eng->smq, oblock, &freed);
                dmc_meta_clear_mapping(eng->meta, res.cblock);
                eng->meta_dirty = DMC_TRUE;
            }
            return DMC_OK;

        case DMC_DECISION_MISS_BYPASS:
            eng->stats.write_misses++;
            return eng->origin->ops->write(eng->origin->ctx,
                                           oblock * eng->block_size + off,
                                           src,
                                           len);

        case DMC_DECISION_PROMOTE:
        case DMC_DECISION_REPLACE:
            eng->stats.write_misses++;
            if (res.decision == DMC_DECISION_REPLACE) {
                st = prepare_replace_locked(eng, &res);
                if (st != DMC_OK) {
                    rollback_policy_locked(eng, oblock, &res, DMC_TRUE);
                    return st;
                }
            }

            /* Write to origin first (writethrough durability) */
            st = eng->origin->ops->write(eng->origin->ctx,
                                         oblock * eng->block_size + off,
                                         src,
                                         len);
            if (st != DMC_OK) {
                rollback_policy_locked(eng, oblock, &res, DMC_FALSE);
                return st;
            }

            /* Populate full cache block */
            if (full_block) {
                st = eng->cache->ops->write(eng->cache->ctx,
                                            (dmc_u64)res.cblock * eng->block_size,
                                            src,
                                            eng->block_size);
            } else {
                st = eng->origin->ops->read(eng->origin->ctx,
                                            oblock * eng->block_size,
                                            eng->scratch_block,
                                            eng->block_size);
                if (st == DMC_OK) {
                    st = eng->cache->ops->write(eng->cache->ctx,
                                                (dmc_u64)res.cblock * eng->block_size,
                                                eng->scratch_block,
                                                eng->block_size);
                }
            }
            if (st != DMC_OK) {
                rollback_policy_locked(eng, oblock, &res, DMC_FALSE);
                return DMC_OK; /* Origin already has the authoritative write */
            }

            dmc_meta_set_mapping(eng->meta, res.cblock, oblock, DMC_FALSE);
            eng->meta_dirty = DMC_TRUE;
            eng->stats.promotions++;

            if (eng->sync_metadata_writes) {
                st = flush_bdev(eng->cache);
                if (st == DMC_OK) {
                    st = commit_metadata_locked(eng, DMC_FALSE);
                }
                if (st != DMC_OK) {
                    return st;
                }
            }
            return DMC_OK;
        }
    }

    /* Writeback mode */
    st = dmc_smq_map(eng->smq, oblock, DMC_TRUE, DMC_TRUE, DMC_TRUE, &res);
    if (st != DMC_OK) {
        return st;
    }

    switch (res.decision) {
    case DMC_DECISION_HIT:
        eng->stats.write_hits++;
        st = eng->cache->ops->write(eng->cache->ctx,
                                    (dmc_u64)res.cblock * eng->block_size + off,
                                    src,
                                    len);
        if (st != DMC_OK) {
            return st;
        }
        if (!res.is_dirty) {
            dmc_smq_set_dirty(eng->smq, res.cblock, DMC_TRUE);
            dmc_meta_set_dirty(eng->meta, res.cblock, DMC_TRUE);
            eng->meta_dirty = DMC_TRUE;
        }
        if (eng->sync_metadata_writes) {
            st = flush_bdev(eng->cache);
            if (st == DMC_OK) {
                st = commit_metadata_locked(eng, DMC_FALSE);
            }
            if (st != DMC_OK) {
                return st;
            }
        }
        maybe_trigger_watermark_writeback_locked(eng);
        return DMC_OK;

    case DMC_DECISION_MISS_BYPASS:
        eng->stats.write_misses++;
        return eng->origin->ops->write(eng->origin->ctx,
                                       oblock * eng->block_size + off,
                                       src,
                                       len);

    case DMC_DECISION_PROMOTE:
    case DMC_DECISION_REPLACE:
        eng->stats.write_misses++;
        if (res.decision == DMC_DECISION_REPLACE) {
            st = prepare_replace_locked(eng, &res);
            if (st != DMC_OK) {
                rollback_policy_locked(eng, oblock, &res, DMC_TRUE);
                return st;
            }
        }

        if (full_block) {
            /* Zero origin I/O for full-block writeback promotion! */
            st = eng->cache->ops->write(eng->cache->ctx,
                                        (dmc_u64)res.cblock * eng->block_size,
                                        src,
                                        eng->block_size);
        } else {
            /* Partial-block write: read-modify-write into cache block */
            st = eng->origin->ops->read(eng->origin->ctx,
                                        oblock * eng->block_size,
                                        eng->scratch_block,
                                        eng->block_size);
            if (st == DMC_OK) {
                dmc_pal_memcpy(eng->scratch_block + off, src, len);
                st = eng->cache->ops->write(eng->cache->ctx,
                                            (dmc_u64)res.cblock * eng->block_size,
                                            eng->scratch_block,
                                            eng->block_size);
            }
        }
        if (st != DMC_OK) {
            rollback_policy_locked(eng, oblock, &res, DMC_FALSE);
            return st;
        }

        dmc_meta_set_mapping(eng->meta, res.cblock, oblock, DMC_TRUE);
        eng->meta_dirty = DMC_TRUE;
        eng->stats.promotions++;

        if (eng->sync_metadata_writes) {
            st = flush_bdev(eng->cache);
            if (st == DMC_OK) {
                st = commit_metadata_locked(eng, DMC_FALSE);
            }
            if (st != DMC_OK) {
                return st;
            }
        }
        maybe_trigger_watermark_writeback_locked(eng);
        return DMC_OK;
    }

    return DMC_ERR_INVALID;
}

/* ---------- Public Lifecycle & I/O API ---------- */

dmc_status_t dmc_engine_create(dmc_bdev_t *origin_dev,
                               dmc_bdev_t *cache_dev,
                               dmc_bdev_t *meta_dev,
                               const dmc_config_t *cfg,
                               dmc_engine_t **out_engine) {
    dmc_config_t local_cfg;
    dmc_engine_t *eng;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_status_t st;
    dmc_u32 i;

    if (!origin_dev || !cache_dev || !meta_dev || !out_engine) {
        return DMC_ERR_INVALID;
    }
    if (!origin_dev->ops || !origin_dev->ops->read || !origin_dev->ops->write ||
        !cache_dev->ops || !cache_dev->ops->read || !cache_dev->ops->write ||
        !meta_dev->ops || !meta_dev->ops->read || !meta_dev->ops->write) {
        return DMC_ERR_INVALID;
    }

    if (cfg) {
        local_cfg = *cfg;
    } else {
        dmc_config_default(&local_cfg);
    }

    if (local_cfg.block_size == 0U) {
        local_cfg.block_size = DMC_DEFAULT_BLOCK_SIZE;
    }
    if (local_cfg.block_size < DMC_MIN_BLOCK_SIZE ||
        local_cfg.block_size > DMC_MAX_BLOCK_SIZE ||
        !dmc_is_power_of_two(local_cfg.block_size)) {
        return DMC_ERR_INVALID;
    }

    origin_blocks = origin_dev->size_bytes / local_cfg.block_size;
    if ((cache_dev->size_bytes / local_cfg.block_size) > 0xFFFFFFFFULL) {
        return DMC_ERR_INVALID;
    }
    cache_blocks = (dmc_u32)(cache_dev->size_bytes / local_cfg.block_size);
    if (origin_blocks == 0ULL || cache_blocks == 0U) {
        return DMC_ERR_NO_SPACE;
    }

    eng = (dmc_engine_t *)dmc_pal_zalloc(sizeof(*eng));
    if (!eng) {
        return DMC_ERR_NOMEM;
    }

    eng->origin = origin_dev;
    eng->cache = cache_dev;
    eng->meta_dev = meta_dev;
    eng->block_size = local_cfg.block_size;
    eng->origin_blocks = origin_blocks;
    eng->cache_blocks = cache_blocks;
    eng->mode = local_cfg.mode;
    eng->dirty_high_watermark = local_cfg.dirty_high_watermark;
    eng->sync_metadata_writes = local_cfg.sync_metadata_writes;

    eng->lock = dmc_pal_mutex_create();
    eng->scratch_block = (dmc_u8 *)dmc_pal_alloc(eng->block_size);
    eng->smq = dmc_smq_create(cache_blocks, local_cfg.sequential_threshold, local_cfg.policy);
    if (!eng->lock || !eng->scratch_block || !eng->smq) {
        if (eng->smq) dmc_smq_destroy(eng->smq);
        if (eng->scratch_block) dmc_pal_free(eng->scratch_block);
        if (eng->lock) dmc_pal_mutex_destroy(eng->lock);
        dmc_pal_free(eng);
        return DMC_ERR_NOMEM;
    }

    if (local_cfg.format_metadata) {
        st = dmc_meta_format(meta_dev, origin_blocks, cache_blocks,
                             eng->block_size, eng->mode, &eng->meta);
    } else {
        st = dmc_meta_open(meta_dev, origin_blocks, cache_blocks,
                           eng->block_size, &eng->meta);
        if (st == DMC_OK) {
            const dmc_u32 *hints = dmc_meta_hints(eng->meta);
            /* Rehydrate SMQ policy structures from recovered on-disk mappings */
            for (i = 0; i < cache_blocks; ++i) {
                dmc_disk_mapping_t m;
                if (dmc_meta_get_mapping(eng->meta, i, &m) == DMC_OK &&
                    (m.flags & DMC_MAP_FLAG_VALID)) {
                    dmc_bool dirty = ((m.flags & DMC_MAP_FLAG_DIRTY) != 0U) ? DMC_TRUE : DMC_FALSE;
                    st = dmc_smq_load_mapping(eng->smq, i, m.oblock, dirty, hints ? hints[i] : 0U);
                    if (st != DMC_OK) {
                        dmc_pal_log(DMC_LOG_ERROR, "Failed to rehydrate cblock %u -> oblock %llu",
                                    i, (unsigned long long)m.oblock);
                        break;
                    }
                }
            }
            if (st == DMC_OK) {
                eng->stats.recovered_from_crash = dmc_meta_was_unclean(eng->meta) ? 1U : 0U;
                /* If recovering dirty blocks into non-writeback mode, flush them first */
                if (eng->mode != DMC_MODE_WRITEBACK && dmc_smq_dirty_count(eng->smq) > 0U) {
                    st = writeback_batch_locked(eng, 0U, NULL);
                }
                if (st == DMC_OK) {
                    dmc_meta_set_mode(eng->meta, eng->mode);
                }
            }
        }
    }

    if (st != DMC_OK) {
        if (eng->meta) dmc_meta_close(eng->meta, DMC_FALSE);
        dmc_smq_destroy(eng->smq);
        dmc_pal_free(eng->scratch_block);
        dmc_pal_mutex_destroy(eng->lock);
        dmc_pal_free(eng);
        return st;
    }

    eng->stats.origin_blocks = origin_blocks;
    eng->stats.cache_blocks = cache_blocks;
    eng->stats.block_size = eng->block_size;
    eng->stats.mode = (dmc_u32)eng->mode;
    eng->stats.policy = (dmc_u32)local_cfg.policy;
    eng->stats.metadata_commits = dmc_meta_commit_count(eng->meta);

    *out_engine = eng;
    return DMC_OK;
}

dmc_status_t dmc_engine_destroy(dmc_engine_t *eng, dmc_bool clean_shutdown) {
    dmc_status_t st = DMC_OK;
    if (!eng) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    if (clean_shutdown) {
        (void)flush_bdev(eng->cache);
        (void)flush_bdev(eng->origin);
        dmc_smq_export_hints(eng->smq, dmc_meta_hints_mut(eng->meta), eng->cache_blocks);
        st = dmc_meta_close(eng->meta, DMC_TRUE);
    } else {
        st = dmc_meta_close(eng->meta, DMC_FALSE);
    }
    eng->meta = NULL;
    dmc_smq_destroy(eng->smq);
    eng->smq = NULL;
    dmc_pal_free(eng->scratch_block);
    eng->scratch_block = NULL;
    dmc_pal_mutex_unlock(eng->lock);

    dmc_pal_mutex_destroy(eng->lock);
    dmc_pal_free(eng);
    return st;
}

dmc_status_t dmc_engine_read(dmc_engine_t *eng,
                             dmc_u64 byte_offset,
                             void *buf,
                             dmc_size_t len) {
    dmc_u8 *out = (dmc_u8 *)buf;
    dmc_size_t remaining = len;
    dmc_u64 cur_off = byte_offset;
    dmc_status_t st = DMC_OK;

    if (!eng || (!buf && len > 0U)) {
        return DMC_ERR_INVALID;
    }
    if (len == 0U) {
        return DMC_OK;
    }
    if (byte_offset > eng->origin->size_bytes ||
        len > (eng->origin->size_bytes - byte_offset)) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    while (remaining > 0U) {
        dmc_oblock_t oblock = cur_off / eng->block_size;
        dmc_u32 blk_off = (dmc_u32)(cur_off % eng->block_size);
        dmc_u32 chunk = eng->block_size - blk_off;
        if ((dmc_size_t)chunk > remaining) {
            chunk = (dmc_u32)remaining;
        }

        st = read_block_locked(eng, oblock, blk_off, out, chunk);
        if (st != DMC_OK) {
            break;
        }

        cur_off += chunk;
        out += chunk;
        remaining -= chunk;
    }
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_write(dmc_engine_t *eng,
                              dmc_u64 byte_offset,
                              const void *buf,
                              dmc_size_t len) {
    const dmc_u8 *in = (const dmc_u8 *)buf;
    dmc_size_t remaining = len;
    dmc_u64 cur_off = byte_offset;
    dmc_status_t st = DMC_OK;

    if (!eng || (!buf && len > 0U)) {
        return DMC_ERR_INVALID;
    }
    if (len == 0U) {
        return DMC_OK;
    }
    if (byte_offset > eng->origin->size_bytes ||
        len > (eng->origin->size_bytes - byte_offset)) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    while (remaining > 0U) {
        dmc_oblock_t oblock = cur_off / eng->block_size;
        dmc_u32 blk_off = (dmc_u32)(cur_off % eng->block_size);
        dmc_u32 chunk = eng->block_size - blk_off;
        if ((dmc_size_t)chunk > remaining) {
            chunk = (dmc_u32)remaining;
        }

        st = write_block_locked(eng, oblock, blk_off, in, chunk);
        if (st != DMC_OK) {
            break;
        }

        cur_off += chunk;
        in += chunk;
        remaining -= chunk;
    }
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_flush(dmc_engine_t *eng) {
    dmc_status_t st;
    if (!eng) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    st = flush_bdev(eng->cache);
    if (st == DMC_OK) {
        st = flush_bdev(eng->origin);
    }
    if (st == DMC_OK && eng->meta_dirty) {
        st = commit_metadata_locked(eng, DMC_FALSE);
    }
    if (st == DMC_OK) {
        eng->stats.flushes++;
    }
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_discard(dmc_engine_t *eng,
                                dmc_u64 byte_offset,
                                dmc_size_t len) {
    dmc_u64 cur_off = byte_offset;
    dmc_size_t remaining = len;
    dmc_status_t st = DMC_OK;

    if (!eng) {
        return DMC_ERR_INVALID;
    }
    if (len == 0U) {
        return DMC_OK;
    }
    if (byte_offset > eng->origin->size_bytes ||
        len > (eng->origin->size_bytes - byte_offset)) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    while (remaining > 0U) {
        dmc_oblock_t oblock = cur_off / eng->block_size;
        dmc_u32 blk_off = (dmc_u32)(cur_off % eng->block_size);
        dmc_u32 chunk = eng->block_size - blk_off;
        if ((dmc_size_t)chunk > remaining) {
            chunk = (dmc_u32)remaining;
        }

        if (oblock < eng->origin_blocks) {
            if (blk_off == 0U && chunk == eng->block_size) {
                /* Full block discard: evict mapping without writeback */
                dmc_cblock_t freed = DMC_INVALID_CBLOCK;
                if (dmc_smq_remove_mapping(eng->smq, oblock, &freed) == DMC_OK) {
                    dmc_meta_clear_mapping(eng->meta, freed);
                    eng->meta_dirty = DMC_TRUE;
                    if (eng->cache->ops->discard) {
                        (void)eng->cache->ops->discard(eng->cache->ctx,
                                                       (dmc_u64)freed * eng->block_size,
                                                       eng->block_size);
                    }
                }
            } else {
                /* Partial block discard: zero affected slice in cached block if present */
                dmc_cblock_t cblock = DMC_INVALID_CBLOCK;
                if (dmc_smq_lookup(eng->smq, oblock, &cblock, NULL)) {
                    dmc_pal_memset(eng->scratch_block, 0, chunk);
                    (void)eng->cache->ops->write(eng->cache->ctx,
                                                 (dmc_u64)cblock * eng->block_size + blk_off,
                                                 eng->scratch_block,
                                                 chunk);
                }
            }
        }

        cur_off += chunk;
        remaining -= chunk;
    }

    if (eng->origin->ops->discard) {
        st = eng->origin->ops->discard(eng->origin->ctx, byte_offset, len);
    }

    if (st == DMC_OK && eng->sync_metadata_writes && eng->meta_dirty) {
        st = commit_metadata_locked(eng, DMC_FALSE);
    }
    if (st == DMC_OK) {
        eng->stats.discards++;
    }
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_writeback_batch(dmc_engine_t *eng,
                                        dmc_u32 max_blocks,
                                        dmc_u32 *out_flushed) {
    dmc_status_t st;
    if (!eng) {
        return DMC_ERR_INVALID;
    }
    dmc_pal_mutex_lock(eng->lock);
    st = writeback_batch_locked(eng, max_blocks, out_flushed);
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_set_mode(dmc_engine_t *eng, dmc_mode_t new_mode) {
    dmc_status_t st = DMC_OK;
    if (!eng || new_mode > DMC_MODE_PASSTHROUGH) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_mutex_lock(eng->lock);
    if (eng->mode == new_mode) {
        dmc_pal_mutex_unlock(eng->lock);
        return DMC_OK;
    }

    /* Leaving WRITEBACK requires flushing all dirty blocks so origin is coherent */
    if (eng->mode == DMC_MODE_WRITEBACK && dmc_smq_dirty_count(eng->smq) > 0U) {
        st = writeback_batch_locked(eng, 0U, NULL);
        if (st != DMC_OK) {
            dmc_pal_mutex_unlock(eng->lock);
            return st;
        }
    }

    eng->mode = new_mode;
    eng->stats.mode = (dmc_u32)new_mode;
    dmc_meta_set_mode(eng->meta, new_mode);
    st = commit_metadata_locked(eng, DMC_FALSE);
    dmc_pal_mutex_unlock(eng->lock);
    return st;
}

dmc_status_t dmc_engine_set_policy(dmc_engine_t *eng, dmc_policy_type_t new_policy) {
    if (!eng || new_policy > DMC_POLICY_CLEANER) {
        return DMC_ERR_INVALID;
    }
    dmc_pal_mutex_lock(eng->lock);
    dmc_smq_set_policy(eng->smq, new_policy);
    eng->stats.policy = (dmc_u32)new_policy;
    dmc_pal_mutex_unlock(eng->lock);
    return DMC_OK;
}

dmc_status_t dmc_engine_get_stats(dmc_engine_t *eng, dmc_stats_t *out_stats) {
    if (!eng || !out_stats) {
        return DMC_ERR_INVALID;
    }
    dmc_pal_mutex_lock(eng->lock);
    eng->stats.used_blocks = dmc_smq_used_count(eng->smq);
    eng->stats.dirty_blocks = dmc_smq_dirty_count(eng->smq);
    eng->stats.metadata_commits = dmc_meta_commit_count(eng->meta);
    *out_stats = eng->stats;
    dmc_pal_mutex_unlock(eng->lock);
    return DMC_OK;
}
