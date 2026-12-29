/*
 * winblockcache - Dual-Bank Atomic On-Disk Metadata Implementation
 *
 * Guarantees sector/page-aligned I/O (4096B) for raw Windows block devices
 * and provides torn-write/power-loss resilience via dual superblock slots
 * and double-buffered mapping/hint banks protected by Castagnoli CRC32C.
 */

#include "dmc_metadata.h"

struct dmc_meta {
    dmc_bdev_t *dev;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_u32 block_size;
    dmc_mode_t mode;

    dmc_u64 generation;
    dmc_u32 active_bank;
    dmc_u64 bank0_offset;
    dmc_u64 bank1_offset;
    dmc_u64 mappings_bytes_exact;
    dmc_u64 mappings_bytes_aligned;
    dmc_u64 hints_bytes_exact;
    dmc_u64 hints_bytes_aligned;

    /* Page-aligned in-memory buffers for direct sector-aligned disk I/O */
    dmc_disk_mapping_t *mappings;
    dmc_u32 *hints;

    dmc_u32 used_count;
    dmc_u32 dirty_count;
    dmc_u64 commit_count;
    dmc_bool was_unclean;
};

static dmc_u64 align_up_page(dmc_u64 val) {
    return (val + (DMC_META_PAGE_SIZE - 1ULL)) & ~((dmc_u64)DMC_META_PAGE_SIZE - 1ULL);
}

static dmc_u32 compute_sb_crc(const dmc_disk_superblock_t *sb) {
    dmc_disk_superblock_t tmp;
    dmc_pal_memcpy(&tmp, sb, sizeof(tmp));
    tmp.superblock_crc32c = 0U;
    return dmc_crc32c(0U, &tmp, sizeof(tmp));
}

dmc_u64 dmc_meta_required_bytes(dmc_u32 cache_blocks) {
    dmc_u64 map_aligned;
    dmc_u64 hint_aligned;
    if (cache_blocks == 0U) {
        return 0ULL;
    }
    map_aligned = align_up_page((dmc_u64)cache_blocks * sizeof(dmc_disk_mapping_t));
    hint_aligned = align_up_page((dmc_u64)cache_blocks * sizeof(dmc_u32));
    return (2ULL * DMC_META_PAGE_SIZE) + 2ULL * (map_aligned + hint_aligned);
}

static dmc_status_t dmc_meta_alloc_struct(dmc_bdev_t *meta_dev,
                                          dmc_u64 origin_blocks,
                                          dmc_u32 cache_blocks,
                                          dmc_u32 block_size,
                                          dmc_mode_t mode,
                                          dmc_meta_t **out_meta) {
    dmc_meta_t *m;
    dmc_u64 req_bytes;

    if (!meta_dev || !meta_dev->ops || !meta_dev->ops->read || !meta_dev->ops->write || !out_meta) {
        return DMC_ERR_INVALID;
    }
    if (cache_blocks == 0U || origin_blocks == 0ULL ||
        block_size < DMC_MIN_BLOCK_SIZE || block_size > DMC_MAX_BLOCK_SIZE ||
        !dmc_is_power_of_two(block_size)) {
        return DMC_ERR_INVALID;
    }

    req_bytes = dmc_meta_required_bytes(cache_blocks);
    if (meta_dev->size_bytes < req_bytes) {
        dmc_pal_log(DMC_LOG_ERROR,
                    "Metadata device too small: have %llu bytes, need %llu bytes for %u cache blocks",
                    (unsigned long long)meta_dev->size_bytes,
                    (unsigned long long)req_bytes,
                    cache_blocks);
        return DMC_ERR_NO_SPACE;
    }

    m = (dmc_meta_t *)dmc_pal_zalloc(sizeof(*m));
    if (!m) {
        return DMC_ERR_NOMEM;
    }

    m->dev = meta_dev;
    m->origin_blocks = origin_blocks;
    m->cache_blocks = cache_blocks;
    m->block_size = block_size;
    m->mode = mode;

    m->mappings_bytes_exact = (dmc_u64)cache_blocks * sizeof(dmc_disk_mapping_t);
    m->mappings_bytes_aligned = align_up_page(m->mappings_bytes_exact);
    m->hints_bytes_exact = (dmc_u64)cache_blocks * sizeof(dmc_u32);
    m->hints_bytes_aligned = align_up_page(m->hints_bytes_exact);

    m->bank0_offset = 2ULL * DMC_META_PAGE_SIZE;
    m->bank1_offset = m->bank0_offset + m->mappings_bytes_aligned + m->hints_bytes_aligned;

    m->mappings = (dmc_disk_mapping_t *)dmc_pal_zalloc((dmc_size_t)m->mappings_bytes_aligned);
    m->hints = (dmc_u32 *)dmc_pal_zalloc((dmc_size_t)m->hints_bytes_aligned);
    if (!m->mappings || !m->hints) {
        if (m->mappings) dmc_pal_free(m->mappings);
        if (m->hints) dmc_pal_free(m->hints);
        dmc_pal_free(m);
        return DMC_ERR_NOMEM;
    }

    *out_meta = m;
    return DMC_OK;
}

static void dmc_meta_free_struct(dmc_meta_t *m) {
    if (!m) {
        return;
    }
    if (m->mappings) {
        dmc_pal_free(m->mappings);
    }
    if (m->hints) {
        dmc_pal_free(m->hints);
    }
    dmc_pal_free(m);
}

dmc_status_t dmc_meta_commit(dmc_meta_t *meta, dmc_bool mark_clean) {
    dmc_u32 target_bank;
    dmc_u64 target_bank_offset;
    dmc_u64 next_gen;
    dmc_u64 sb_offset;
    dmc_disk_superblock_t *sb;
    dmc_status_t st;

    if (!meta || !meta->dev) {
        return DMC_ERR_INVALID;
    }

    target_bank = (meta->generation == 0ULL) ? 0U : (1U - meta->active_bank);
    target_bank_offset = (target_bank == 0U) ? meta->bank0_offset : meta->bank1_offset;
    next_gen = meta->generation + 1ULL;
    sb_offset = (next_gen & 1ULL) ? 0ULL : (dmc_u64)DMC_META_PAGE_SIZE;

    /* Step 1: Write mappings and hints to the INACTIVE metadata bank */
    st = meta->dev->ops->write(meta->dev->ctx,
                               target_bank_offset,
                               meta->mappings,
                               (dmc_size_t)meta->mappings_bytes_aligned);
    if (st != DMC_OK) {
        return st;
    }

    st = meta->dev->ops->write(meta->dev->ctx,
                               target_bank_offset + meta->mappings_bytes_aligned,
                               meta->hints,
                               (dmc_size_t)meta->hints_bytes_aligned);
    if (st != DMC_OK) {
        return st;
    }

    /* Step 2: Flush metadata device so bank contents are durable before superblock flip */
    if (meta->dev->ops->flush) {
        st = meta->dev->ops->flush(meta->dev->ctx);
        if (st != DMC_OK) {
            return st;
        }
    }

    /* Step 3: Assemble and write the new superblock into the alternate slot */
    sb = (dmc_disk_superblock_t *)dmc_pal_zalloc(sizeof(*sb));
    if (!sb) {
        return DMC_ERR_NOMEM;
    }

    sb->magic = DMC_SB_MAGIC;
    sb->version = DMC_META_VERSION;
    sb->flags = mark_clean ? DMC_SB_FLAG_CLEAN_SHUTDOWN : 0U;
    sb->generation = next_gen;
    sb->active_bank = target_bank;
    sb->block_size = meta->block_size;
    sb->origin_blocks = meta->origin_blocks;
    sb->cache_blocks = meta->cache_blocks;
    sb->cache_mode = (dmc_u32)meta->mode;
    sb->bank0_offset = meta->bank0_offset;
    sb->bank1_offset = meta->bank1_offset;
    sb->mappings_bytes = meta->mappings_bytes_exact;
    sb->hints_bytes = meta->hints_bytes_exact;
    sb->mappings_crc32c = dmc_crc32c(0U, meta->mappings, (dmc_size_t)meta->mappings_bytes_exact);
    sb->hints_crc32c = dmc_crc32c(0U, meta->hints, (dmc_size_t)meta->hints_bytes_exact);
    sb->superblock_crc32c = compute_sb_crc(sb);

    st = meta->dev->ops->write(meta->dev->ctx, sb_offset, sb, sizeof(*sb));
    dmc_pal_free(sb);
    if (st != DMC_OK) {
        return st;
    }

    /* Step 4: Flush metadata device to complete atomic generation commit */
    if (meta->dev->ops->flush) {
        st = meta->dev->ops->flush(meta->dev->ctx);
        if (st != DMC_OK) {
            return st;
        }
    }

    meta->generation = next_gen;
    meta->active_bank = target_bank;
    meta->commit_count++;
    return DMC_OK;
}

dmc_status_t dmc_meta_format(dmc_bdev_t *meta_dev,
                             dmc_u64 origin_blocks,
                             dmc_u32 cache_blocks,
                             dmc_u32 block_size,
                             dmc_mode_t mode,
                             dmc_meta_t **out_meta) {
    dmc_meta_t *m = NULL;
    dmc_disk_superblock_t *zero_page;
    dmc_u32 i;
    dmc_status_t st;

    st = dmc_meta_alloc_struct(meta_dev, origin_blocks, cache_blocks, block_size, mode, &m);
    if (st != DMC_OK) {
        return st;
    }

    for (i = 0; i < cache_blocks; ++i) {
        m->mappings[i].oblock = DMC_INVALID_OBLOCK;
        m->mappings[i].flags = 0U;
        m->mappings[i].reserved = 0U;
    }

    /* Clear both superblock slots first so stale superblocks from prior formats cannot confuse recovery */
    zero_page = (dmc_disk_superblock_t *)dmc_pal_zalloc(sizeof(*zero_page));
    if (!zero_page) {
        dmc_meta_free_struct(m);
        return DMC_ERR_NOMEM;
    }
    st = meta_dev->ops->write(meta_dev->ctx, 0ULL, zero_page, sizeof(*zero_page));
    if (st == DMC_OK) {
        st = meta_dev->ops->write(meta_dev->ctx, (dmc_u64)DMC_META_PAGE_SIZE, zero_page, sizeof(*zero_page));
    }
    dmc_pal_free(zero_page);
    if (st != DMC_OK) {
        dmc_meta_free_struct(m);
        return st;
    }

    /* Write generation 1 (unclean / mounted state) */
    st = dmc_meta_commit(m, DMC_FALSE);
    if (st != DMC_OK) {
        dmc_meta_free_struct(m);
        return st;
    }

    m->was_unclean = DMC_FALSE;
    *out_meta = m;
    return DMC_OK;
}

static dmc_bool validate_superblock(const dmc_disk_superblock_t *sb,
                                    dmc_u64 dev_size,
                                    dmc_u64 expected_origin_blocks,
                                    dmc_u32 expected_cache_blocks,
                                    dmc_u32 expected_block_size) {
    dmc_u32 expected_crc;
    dmc_u64 req_bytes;

    if (sb->magic != DMC_SB_MAGIC) {
        return DMC_FALSE;
    }
    if (sb->version != DMC_META_VERSION) {
        return DMC_FALSE;
    }
    if (sb->generation == 0ULL || sb->active_bank > 1U) {
        return DMC_FALSE;
    }
    if (sb->cache_blocks == 0U || sb->origin_blocks == 0ULL) {
        return DMC_FALSE;
    }
    if (sb->block_size < DMC_MIN_BLOCK_SIZE || sb->block_size > DMC_MAX_BLOCK_SIZE ||
        !dmc_is_power_of_two(sb->block_size)) {
        return DMC_FALSE;
    }
    if (expected_origin_blocks != 0ULL && sb->origin_blocks != expected_origin_blocks) {
        return DMC_FALSE;
    }
    if (expected_cache_blocks != 0U && sb->cache_blocks != expected_cache_blocks) {
        return DMC_FALSE;
    }
    if (expected_block_size != 0U && sb->block_size != expected_block_size) {
        return DMC_FALSE;
    }
    if (sb->cache_mode > (dmc_u32)DMC_MODE_PASSTHROUGH) {
        return DMC_FALSE;
    }

    req_bytes = dmc_meta_required_bytes(sb->cache_blocks);
    if (dev_size < req_bytes) {
        return DMC_FALSE;
    }

    expected_crc = compute_sb_crc(sb);
    if (expected_crc != sb->superblock_crc32c) {
        return DMC_FALSE;
    }

    return DMC_TRUE;
}

static dmc_status_t try_load_bank(dmc_meta_t *m, const dmc_disk_superblock_t *sb) {
    dmc_u64 bank_off;
    dmc_u32 map_crc;
    dmc_u32 hint_crc;
    dmc_u32 i;
    dmc_status_t st;

    bank_off = (sb->active_bank == 0U) ? sb->bank0_offset : sb->bank1_offset;

    st = m->dev->ops->read(m->dev->ctx,
                           bank_off,
                           m->mappings,
                           (dmc_size_t)m->mappings_bytes_aligned);
    if (st != DMC_OK) {
        return st;
    }

    st = m->dev->ops->read(m->dev->ctx,
                           bank_off + m->mappings_bytes_aligned,
                           m->hints,
                           (dmc_size_t)m->hints_bytes_aligned);
    if (st != DMC_OK) {
        return st;
    }

    map_crc = dmc_crc32c(0U, m->mappings, (dmc_size_t)m->mappings_bytes_exact);
    hint_crc = dmc_crc32c(0U, m->hints, (dmc_size_t)m->hints_bytes_exact);
    if (map_crc != sb->mappings_crc32c || hint_crc != sb->hints_crc32c) {
        dmc_pal_log(DMC_LOG_WARN,
                    "Metadata bank %u CRC mismatch for generation %llu (map %08x/%08x, hints %08x/%08x)",
                    sb->active_bank,
                    (unsigned long long)sb->generation,
                    map_crc, sb->mappings_crc32c,
                    hint_crc, sb->hints_crc32c);
        return DMC_ERR_CORRUPT;
    }

    m->generation = sb->generation;
    m->active_bank = sb->active_bank;
    m->mode = (dmc_mode_t)sb->cache_mode;
    m->was_unclean = ((sb->flags & DMC_SB_FLAG_CLEAN_SHUTDOWN) == 0U) ? DMC_TRUE : DMC_FALSE;
    m->used_count = 0U;
    m->dirty_count = 0U;

    for (i = 0; i < m->cache_blocks; ++i) {
        if (m->mappings[i].flags & DMC_MAP_FLAG_VALID) {
            if (m->mappings[i].oblock >= m->origin_blocks) {
                return DMC_ERR_CORRUPT;
            }
            m->used_count++;
            if (m->mappings[i].flags & DMC_MAP_FLAG_DIRTY) {
                m->dirty_count++;
            }
        }
    }

    return DMC_OK;
}

dmc_status_t dmc_meta_open(dmc_bdev_t *meta_dev,
                           dmc_u64 expected_origin_blocks,
                           dmc_u32 expected_cache_blocks,
                           dmc_u32 expected_block_size,
                           dmc_meta_t **out_meta) {
    dmc_disk_superblock_t *slots;
    dmc_bool valid[2];
    int order[2];
    int nvalid = 0;
    int idx;
    dmc_status_t st;

    if (!meta_dev || !meta_dev->ops || !meta_dev->ops->read || !meta_dev->ops->write || !out_meta) {
        return DMC_ERR_INVALID;
    }
    if (meta_dev->size_bytes < (2ULL * DMC_META_PAGE_SIZE)) {
        return DMC_ERR_NO_SPACE;
    }

    slots = (dmc_disk_superblock_t *)dmc_pal_zalloc(2U * sizeof(dmc_disk_superblock_t));
    if (!slots) {
        return DMC_ERR_NOMEM;
    }

    st = meta_dev->ops->read(meta_dev->ctx, 0ULL, &slots[0], sizeof(dmc_disk_superblock_t));
    if (st != DMC_OK) {
        dmc_pal_free(slots);
        return st;
    }
    st = meta_dev->ops->read(meta_dev->ctx, (dmc_u64)DMC_META_PAGE_SIZE, &slots[1], sizeof(dmc_disk_superblock_t));
    if (st != DMC_OK) {
        dmc_pal_free(slots);
        return st;
    }

    valid[0] = validate_superblock(&slots[0], meta_dev->size_bytes,
                                   expected_origin_blocks, expected_cache_blocks, expected_block_size);
    valid[1] = validate_superblock(&slots[1], meta_dev->size_bytes,
                                   expected_origin_blocks, expected_cache_blocks, expected_block_size);

    if (valid[0] && valid[1]) {
        if (slots[0].generation >= slots[1].generation) {
            order[0] = 0;
            order[1] = 1;
        } else {
            order[0] = 1;
            order[1] = 0;
        }
        nvalid = 2;
    } else if (valid[0]) {
        order[0] = 0;
        nvalid = 1;
    } else if (valid[1]) {
        order[0] = 1;
        nvalid = 1;
    } else {
        dmc_pal_free(slots);
        return DMC_ERR_CORRUPT;
    }

    for (idx = 0; idx < nvalid; ++idx) {
        const dmc_disk_superblock_t *cand = &slots[order[idx]];
        dmc_meta_t *m = NULL;

        st = dmc_meta_alloc_struct(meta_dev,
                                   cand->origin_blocks,
                                   cand->cache_blocks,
                                   cand->block_size,
                                   (dmc_mode_t)cand->cache_mode,
                                   &m);
        if (st != DMC_OK) {
            dmc_pal_free(slots);
            return st;
        }

        st = try_load_bank(m, cand);
        if (st == DMC_OK) {
            /* If we had to fall back to the older superblock slot, flag unclean recovery */
            if (idx > 0) {
                m->was_unclean = DMC_TRUE;
            }
            /* Mark mounted (unclean until clean shutdown) via a new commit */
            st = dmc_meta_commit(m, DMC_FALSE);
            if (st != DMC_OK) {
                dmc_meta_free_struct(m);
                dmc_pal_free(slots);
                return st;
            }
            dmc_pal_free(slots);
            *out_meta = m;
            return DMC_OK;
        }

        dmc_meta_free_struct(m);
    }

    dmc_pal_free(slots);
    return DMC_ERR_CORRUPT;
}

dmc_status_t dmc_meta_close(dmc_meta_t *meta, dmc_bool clean_shutdown) {
    dmc_status_t st = DMC_OK;
    if (!meta) {
        return DMC_ERR_INVALID;
    }
    if (clean_shutdown) {
        st = dmc_meta_commit(meta, DMC_TRUE);
    }
    dmc_meta_free_struct(meta);
    return st;
}

dmc_status_t dmc_meta_get_mapping(const dmc_meta_t *meta,
                                  dmc_cblock_t cblock,
                                  dmc_disk_mapping_t *out_map) {
    if (!meta || !out_map || cblock >= meta->cache_blocks) {
        return DMC_ERR_INVALID;
    }
    *out_map = meta->mappings[cblock];
    return DMC_OK;
}

dmc_status_t dmc_meta_set_mapping(dmc_meta_t *meta,
                                  dmc_cblock_t cblock,
                                  dmc_oblock_t oblock,
                                  dmc_bool dirty) {
    dmc_disk_mapping_t *entry;
    if (!meta || cblock >= meta->cache_blocks || oblock >= meta->origin_blocks) {
        return DMC_ERR_INVALID;
    }

    entry = &meta->mappings[cblock];
    if (entry->flags & DMC_MAP_FLAG_VALID) {
        if (entry->flags & DMC_MAP_FLAG_DIRTY) {
            meta->dirty_count--;
        }
    } else {
        meta->used_count++;
    }

    entry->oblock = oblock;
    entry->flags = DMC_MAP_FLAG_VALID | (dirty ? DMC_MAP_FLAG_DIRTY : 0U);
    entry->reserved = 0U;

    if (dirty) {
        meta->dirty_count++;
    }
    return DMC_OK;
}

dmc_status_t dmc_meta_clear_mapping(dmc_meta_t *meta, dmc_cblock_t cblock) {
    dmc_disk_mapping_t *entry;
    if (!meta || cblock >= meta->cache_blocks) {
        return DMC_ERR_INVALID;
    }

    entry = &meta->mappings[cblock];
    if (entry->flags & DMC_MAP_FLAG_VALID) {
        meta->used_count--;
        if (entry->flags & DMC_MAP_FLAG_DIRTY) {
            meta->dirty_count--;
        }
    }

    entry->oblock = DMC_INVALID_OBLOCK;
    entry->flags = 0U;
    entry->reserved = 0U;
    return DMC_OK;
}

dmc_status_t dmc_meta_set_dirty(dmc_meta_t *meta,
                                dmc_cblock_t cblock,
                                dmc_bool dirty) {
    dmc_disk_mapping_t *entry;
    dmc_bool was_dirty;

    if (!meta || cblock >= meta->cache_blocks) {
        return DMC_ERR_INVALID;
    }
    entry = &meta->mappings[cblock];
    if ((entry->flags & DMC_MAP_FLAG_VALID) == 0U) {
        return DMC_ERR_NOT_FOUND;
    }

    was_dirty = ((entry->flags & DMC_MAP_FLAG_DIRTY) != 0U) ? DMC_TRUE : DMC_FALSE;
    if (dirty && !was_dirty) {
        entry->flags |= DMC_MAP_FLAG_DIRTY;
        meta->dirty_count++;
    } else if (!dirty && was_dirty) {
        entry->flags &= ~DMC_MAP_FLAG_DIRTY;
        meta->dirty_count--;
    }
    return DMC_OK;
}

void dmc_meta_set_mode(dmc_meta_t *meta, dmc_mode_t mode) {
    if (meta) {
        meta->mode = mode;
    }
}

dmc_mode_t dmc_meta_get_mode(const dmc_meta_t *meta) {
    return meta ? meta->mode : DMC_MODE_WRITETHROUGH;
}

dmc_u32 *dmc_meta_hints_mut(dmc_meta_t *meta) {
    return meta ? meta->hints : NULL;
}

const dmc_u32 *dmc_meta_hints(const dmc_meta_t *meta) {
    return meta ? meta->hints : NULL;
}

dmc_bool dmc_meta_was_unclean(const dmc_meta_t *meta) {
    return meta ? meta->was_unclean : DMC_FALSE;
}

dmc_u64 dmc_meta_generation(const dmc_meta_t *meta) {
    return meta ? meta->generation : 0ULL;
}

dmc_u32 dmc_meta_cache_blocks(const dmc_meta_t *meta) {
    return meta ? meta->cache_blocks : 0U;
}

dmc_u64 dmc_meta_origin_blocks(const dmc_meta_t *meta) {
    return meta ? meta->origin_blocks : 0ULL;
}

dmc_u32 dmc_meta_block_size(const dmc_meta_t *meta) {
    return meta ? meta->block_size : 0U;
}

dmc_u32 dmc_meta_used_count(const dmc_meta_t *meta) {
    return meta ? meta->used_count : 0U;
}

dmc_u32 dmc_meta_dirty_count(const dmc_meta_t *meta) {
    return meta ? meta->dirty_count : 0U;
}

dmc_u64 dmc_meta_commit_count(const dmc_meta_t *meta) {
    return meta ? meta->commit_count : 0ULL;
}
