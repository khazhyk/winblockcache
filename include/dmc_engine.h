/*
 * winblockcache - Core Block Caching Engine API
 *
 * Orchestrates origin/cache/metadata block devices, SMQ/Cleaner policy,
 * writethrough/writeback/passthrough semantics, arbitrary-offset I/O splitting,
 * discard/TRIM invalidation, background writeback, and atomic flush barriers.
 */

#ifndef DMC_ENGINE_H
#define DMC_ENGINE_H

#include "dmcache_pal.h"
#include "dmc_metadata.h"
#include "dmc_smq.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dmc_engine dmc_engine_t;

/* Populates a dmc_config_t with recommended dm-cache defaults. */
void dmc_config_default(dmc_config_t *cfg);

/*
 * Creates or recovers a dm-cache engine instance over the three block devices.
 * The caller owns the dmc_bdev_t lifetimes and must keep them valid until
 * dmc_engine_destroy() returns.
 */
dmc_status_t dmc_engine_create(dmc_bdev_t *origin_dev,
                               dmc_bdev_t *cache_dev,
                               dmc_bdev_t *meta_dev,
                               const dmc_config_t *cfg,
                               dmc_engine_t **out_engine);

/*
 * Tears down the engine.
 * If clean_shutdown is true:
 *   - Flushes all cache/origin data
 *   - Exports SMQ policy hints to metadata
 *   - Atomically commits metadata with DMC_SB_FLAG_CLEAN_SHUTDOWN
 * If clean_shutdown is false:
 *   - Simulates sudden power loss / crash (no final flush or clean commit)
 */
dmc_status_t dmc_engine_destroy(dmc_engine_t *eng, dmc_bool clean_shutdown);

/* Block I/O entry points (support arbitrary byte offsets and multi-block spans). */
dmc_status_t dmc_engine_read(dmc_engine_t *eng,
                             dmc_u64 byte_offset,
                             void *buf,
                             dmc_size_t len);

dmc_status_t dmc_engine_write(dmc_engine_t *eng,
                              dmc_u64 byte_offset,
                              const void *buf,
                              dmc_size_t len);

/* Durability barrier: flushes cache + origin and commits metadata atomically. */
dmc_status_t dmc_engine_flush(dmc_engine_t *eng);

/* TRIM / UNMAP: invalidates covered cache blocks and forwards to origin. */
dmc_status_t dmc_engine_discard(dmc_engine_t *eng,
                                dmc_u64 byte_offset,
                                dmc_size_t len);

/*
 * Flushes up to `max_blocks` dirty blocks (0 = all dirty blocks) from cache
 * back to origin, updates metadata, and commits. Safe to invoke periodically
 * from a background worker thread or explicitly via IOCTL_DMC_FLUSH_DIRTY.
 */
dmc_status_t dmc_engine_writeback_batch(dmc_engine_t *eng,
                                        dmc_u32 max_blocks,
                                        dmc_u32 *out_flushed);

/*
 * Dynamically changes caching mode.
 * Switching away from WRITEBACK automatically flushes all dirty blocks first
 * so origin is guaranteed coherent before entering WRITETHROUGH or PASSTHROUGH.
 */
dmc_status_t dmc_engine_set_mode(dmc_engine_t *eng, dmc_mode_t new_mode);

/* Switches active eviction policy (DMC_POLICY_SMQ <-> DMC_POLICY_CLEANER). */
dmc_status_t dmc_engine_set_policy(dmc_engine_t *eng, dmc_policy_type_t new_policy);

/* Copies an atomic snapshot of runtime statistics. */
dmc_status_t dmc_engine_get_stats(dmc_engine_t *eng, dmc_stats_t *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* DMC_ENGINE_H */
