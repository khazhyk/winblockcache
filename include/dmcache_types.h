/*
 * winblockcache - Portable types, constants, and status codes
 *
 * Compatible with both Windows Kernel-Mode Driver Framework (WDK C/C++)
 * and standard C11 user-mode compilers (MSVC, GCC, Clang).
 */

#ifndef DMCACHE_TYPES_H
#define DMCACHE_TYPES_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UINT8   dmc_u8;
typedef UINT16  dmc_u16;
typedef UINT32  dmc_u32;
typedef UINT64  dmc_u64;
typedef INT32   dmc_i32;
typedef INT64   dmc_i64;
typedef SIZE_T  dmc_size_t;
typedef BOOLEAN dmc_bool;
#define DMC_TRUE  TRUE
#define DMC_FALSE FALSE
#else
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
typedef uint8_t  dmc_u8;
typedef uint16_t dmc_u16;
typedef uint32_t dmc_u32;
typedef uint64_t dmc_u64;
typedef int32_t  dmc_i32;
typedef int64_t  dmc_i64;
typedef size_t   dmc_size_t;
typedef bool     dmc_bool;
#define DMC_TRUE  true
#define DMC_FALSE false
#endif

#if defined(_MSC_VER)
#define DMC_PACK_BEGIN __pragma(pack(push, 1))
#define DMC_PACK_END   __pragma(pack(pop))
#define DMC_PACKED
#define DMC_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define DMC_PACK_BEGIN
#define DMC_PACK_END
#define DMC_PACKED __attribute__((packed))
#define DMC_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Fundamental block indices matching Linux dm-cache terminology */
typedef dmc_u64 dmc_oblock_t; /* Origin (slow backing device) block index */
typedef dmc_u32 dmc_cblock_t; /* Cache (fast SSD/NVMe device) block index */

#define DMC_INVALID_OBLOCK ((dmc_oblock_t)(~0ULL))
#define DMC_INVALID_CBLOCK ((dmc_cblock_t)(~0U))

/* Block size bounds (matching Linux dm-cache: 32 KiB min, 1 GiB max, power of 2) */
#define DMC_MIN_BLOCK_SIZE     (32U * 1024U)
#define DMC_DEFAULT_BLOCK_SIZE (64U * 1024U)
#define DMC_MAX_BLOCK_SIZE     (1024U * 1024U * 1024U)
#define DMC_META_PAGE_SIZE     4096U

/* Status codes */
typedef enum dmc_status {
    DMC_OK = 0,
    DMC_ERR_INVALID = -1,
    DMC_ERR_NOMEM = -2,
    DMC_ERR_IO = -3,
    DMC_ERR_CORRUPT = -4,
    DMC_ERR_NOT_FOUND = -5,
    DMC_ERR_BUSY = -6,
    DMC_ERR_NO_SPACE = -7,
    DMC_ERR_DIRTY = -8,
    DMC_ERR_UNSUPPORTED = -9,
    DMC_ERR_EXISTS = -10
} dmc_status_t;

/* Cache operating modes (identical semantics to Linux dm-cache) */
typedef enum dmc_mode {
    DMC_MODE_WRITETHROUGH = 0,
    DMC_MODE_WRITEBACK    = 1,
    DMC_MODE_PASSTHROUGH  = 2
} dmc_mode_t;

/* Eviction / migration policy types */
typedef enum dmc_policy_type {
    DMC_POLICY_SMQ     = 0, /* Stochastic Multi-Queue (default in modern Linux dm-cache) */
    DMC_POLICY_CLEANER = 1  /* Drain all dirty blocks to origin; no new promotions */
} dmc_policy_type_t;

/* Runtime statistics snapshot */
typedef struct dmc_stats {
    dmc_u64 read_hits;
    dmc_u64 read_misses;
    dmc_u64 write_hits;
    dmc_u64 write_misses;
    dmc_u64 promotions;
    dmc_u64 demotions;
    dmc_u64 writebacks;
    dmc_u64 discards;
    dmc_u64 flushes;
    dmc_u64 metadata_commits;
    dmc_u64 origin_blocks;
    dmc_u32 cache_blocks;
    dmc_u32 used_blocks;
    dmc_u32 dirty_blocks;
    dmc_u32 block_size;
    dmc_u32 mode;
    dmc_u32 policy;
    dmc_u32 recovered_from_crash;
} dmc_stats_t;

/* Engine creation / open parameters */
typedef struct dmc_config {
    dmc_u32 block_size;           /* Bytes per cache block (power of 2, >= 32 KiB) */
    dmc_mode_t mode;              /* WRITETHROUGH / WRITEBACK / PASSTHROUGH */
    dmc_policy_type_t policy;     /* SMQ or CLEANER */
    dmc_u32 migration_threshold;  /* Max bytes/sec (0 = unlimited) or per-burst cap */
    dmc_u32 dirty_high_watermark; /* Percent (0-100) to trigger eager writeback (default 70) */
    dmc_u32 sequential_threshold; /* Contiguous block hits before treating as seq scan (default 16) */
    dmc_bool format_metadata;     /* True to initialize fresh metadata; false to open/recover existing */
    dmc_bool sync_metadata_writes;/* True to commit metadata after every dirty/mapping state change */
} dmc_config_t;

static inline dmc_bool dmc_is_power_of_two(dmc_u32 v) {
    return (v != 0U) && ((v & (v - 1U)) == 0U);
}

#ifdef __cplusplus
}
#endif

#endif /* DMCACHE_TYPES_H */
