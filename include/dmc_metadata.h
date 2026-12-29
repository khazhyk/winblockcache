/*
 * winblockcache - Crash-Safe Dual-Bank On-Disk Metadata Layer
 *
 * Disk Layout (4096-byte page aligned):
 *   Page 0 (0x0000): Superblock Slot A (CRC32C protected)
 *   Page 1 (0x1000): Superblock Slot B (CRC32C protected)
 *   Bank 0         : [Mapping Table (cblocks * 16B)] [Policy Hints (cblocks * 4B)]
 *   Bank 1         : [Mapping Table (cblocks * 16B)] [Policy Hints (cblocks * 4B)]
 *
 * Atomic Commit Protocol:
 *   1. Caller flushes cache data device so referenced cache blocks are durable.
 *   2. Write complete mapping table & hints to the INACTIVE bank (1 - active_bank).
 *   3. Flush metadata device.
 *   4. Write new superblock (generation + 1, active_bank flipped, CRC32C) to
 *      the alternate superblock slot ((generation + 1) & 1).
 *   5. Flush metadata device.
 *
 * Power failure at any step leaves the previously committed superblock + bank
 * intact and CRC-verifiable.
 */

#ifndef DMC_METADATA_H
#define DMC_METADATA_H

#include "dmcache_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DMC_SB_MAGIC            0x484341434B4C4257ULL /* "WBLKCACH" little-endian */
#define DMC_META_VERSION        1U

/* Superblock flags */
#define DMC_SB_FLAG_CLEAN_SHUTDOWN (1U << 0)
#define DMC_SB_FLAG_NEEDS_CHECK    (1U << 1)

/* Mapping entry flags */
#define DMC_MAP_FLAG_VALID      (1U << 0)
#define DMC_MAP_FLAG_DIRTY      (1U << 1)
#define DMC_MAP_FLAG_DISCARDED  (1U << 2)

DMC_PACK_BEGIN
typedef struct dmc_disk_superblock {
    dmc_u64 magic;
    dmc_u32 version;
    dmc_u32 flags;
    dmc_u64 generation;
    dmc_u32 active_bank;        /* 0 or 1 */
    dmc_u32 block_size;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_u32 cache_mode;
    dmc_u64 bank0_offset;
    dmc_u64 bank1_offset;
    dmc_u64 mappings_bytes;
    dmc_u64 hints_bytes;
    dmc_u32 mappings_crc32c;
    dmc_u32 hints_crc32c;
    dmc_u32 superblock_crc32c;  /* CRC32C over entire 4096B page with this field = 0 */
    dmc_u32 reserved0;
    dmc_u8  padding[DMC_META_PAGE_SIZE - 96];
} DMC_PACKED dmc_disk_superblock_t;

typedef struct dmc_disk_mapping {
    dmc_u64 oblock;
    dmc_u32 flags;
    dmc_u32 reserved;
} DMC_PACKED dmc_disk_mapping_t;
DMC_PACK_END

DMC_STATIC_ASSERT(sizeof(dmc_disk_superblock_t) == DMC_META_PAGE_SIZE,
                  "dmc_disk_superblock_t must be exactly 4096 bytes");
DMC_STATIC_ASSERT(sizeof(dmc_disk_mapping_t) == 16,
                  "dmc_disk_mapping_t must be exactly 16 bytes");

typedef struct dmc_meta dmc_meta_t;

/* Computes minimum metadata device size in bytes for a given cache block count. */
dmc_u64 dmc_meta_required_bytes(dmc_u32 cache_blocks);

/* Formats a fresh metadata device and writes initial generation 1 superblock. */
dmc_status_t dmc_meta_format(dmc_bdev_t *meta_dev,
                             dmc_u64 origin_blocks,
                             dmc_u32 cache_blocks,
                             dmc_u32 block_size,
                             dmc_mode_t mode,
                             dmc_meta_t **out_meta);

/*
 * Opens and validates existing metadata, performing automatic dual-slot crash
 * recovery if the previous session did not shut down cleanly or a torn write
 * occurred during a commit.
 */
dmc_status_t dmc_meta_open(dmc_bdev_t *meta_dev,
                           dmc_u64 expected_origin_blocks,
                           dmc_u32 expected_cache_blocks,
                           dmc_u32 expected_block_size,
                           dmc_meta_t **out_meta);

/* Closes metadata handle; if clean_shutdown is true, commits with CLEAN flag. */
dmc_status_t dmc_meta_close(dmc_meta_t *meta, dmc_bool clean_shutdown);

/* Atomically commits in-memory mappings & hints to disk via dual-bank swap. */
dmc_status_t dmc_meta_commit(dmc_meta_t *meta, dmc_bool mark_clean);

/* Mapping accessors */
dmc_status_t dmc_meta_get_mapping(const dmc_meta_t *meta,
                                  dmc_cblock_t cblock,
                                  dmc_disk_mapping_t *out_map);

dmc_status_t dmc_meta_set_mapping(dmc_meta_t *meta,
                                  dmc_cblock_t cblock,
                                  dmc_oblock_t oblock,
                                  dmc_bool dirty);

dmc_status_t dmc_meta_clear_mapping(dmc_meta_t *meta, dmc_cblock_t cblock);

dmc_status_t dmc_meta_set_dirty(dmc_meta_t *meta,
                                dmc_cblock_t cblock,
                                dmc_bool dirty);

void dmc_meta_set_mode(dmc_meta_t *meta, dmc_mode_t mode);
dmc_mode_t dmc_meta_get_mode(const dmc_meta_t *meta);

/* Policy hint array accessors */
dmc_u32 *dmc_meta_hints_mut(dmc_meta_t *meta);
const dmc_u32 *dmc_meta_hints(const dmc_meta_t *meta);

/* Metadata state inspection */
dmc_bool dmc_meta_was_unclean(const dmc_meta_t *meta);
dmc_u64  dmc_meta_generation(const dmc_meta_t *meta);
dmc_u32  dmc_meta_cache_blocks(const dmc_meta_t *meta);
dmc_u64  dmc_meta_origin_blocks(const dmc_meta_t *meta);
dmc_u32  dmc_meta_block_size(const dmc_meta_t *meta);
dmc_u32  dmc_meta_used_count(const dmc_meta_t *meta);
dmc_u32  dmc_meta_dirty_count(const dmc_meta_t *meta);
dmc_u64  dmc_meta_commit_count(const dmc_meta_t *meta);

#ifdef __cplusplus
}
#endif

#endif /* DMC_METADATA_H */
