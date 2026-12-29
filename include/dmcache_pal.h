/*
 * winblockcache - Platform Abstraction Layer (PAL)
 *
 * Isolates all OS-specific primitives (memory allocation, mutexes, time,
 * logging, block device I/O) so the core cache engine compiles identically
 * in Windows kernel mode (KMDF/WDK) and user mode (Linux/Windows).
 */

#ifndef DMCACHE_PAL_H
#define DMCACHE_PAL_H

#include "dmcache_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dmc_log_level {
    DMC_LOG_ERROR = 0,
    DMC_LOG_WARN  = 1,
    DMC_LOG_INFO  = 2,
    DMC_LOG_DEBUG = 3
} dmc_log_level_t;

/*
 * Abstract block device operations.
 * Implemented by WDFIOTARGET wrappers in the Windows kernel driver,
 * and by file/memory-backed block devices in user-mode tests & simulator.
 */
typedef struct dmc_bdev dmc_bdev_t;

typedef struct dmc_bdev_ops {
    dmc_status_t (*read)(void *ctx, dmc_u64 byte_offset, void *buf, dmc_size_t len);
    dmc_status_t (*write)(void *ctx, dmc_u64 byte_offset, const void *buf, dmc_size_t len);
    dmc_status_t (*flush)(void *ctx);
    dmc_status_t (*discard)(void *ctx, dmc_u64 byte_offset, dmc_size_t len); /* Optional: may be NULL */
} dmc_bdev_ops_t;

struct dmc_bdev {
    void *ctx;
    const dmc_bdev_ops_t *ops;
    dmc_u64 size_bytes;
    dmc_u32 sector_size;
};

/* Opaque mutex handle managed by the platform */
typedef struct dmc_mutex dmc_mutex_t;

/* Memory management (implemented by pal_wdk.c or pal_user.c) */
void *dmc_pal_alloc(dmc_size_t size);
void *dmc_pal_zalloc(dmc_size_t size);
void  dmc_pal_free(void *ptr);

/* Memory operations */
void *dmc_pal_memcpy(void *dst, const void *src, dmc_size_t len);
void *dmc_pal_memset(void *dst, int val, dmc_size_t len);
int   dmc_pal_memcmp(const void *a, const void *b, dmc_size_t len);

/* Mutex primitives (usable at PASSIVE_LEVEL in kernel mode) */
dmc_mutex_t *dmc_pal_mutex_create(void);
void         dmc_pal_mutex_destroy(dmc_mutex_t *mtx);
void         dmc_pal_mutex_lock(dmc_mutex_t *mtx);
void         dmc_pal_mutex_unlock(dmc_mutex_t *mtx);

/* Monotonic millisecond timestamp */
dmc_u64 dmc_pal_now_ms(void);

/* Logging */
void dmc_pal_log(dmc_log_level_t level, const char *fmt, ...);

/* Castagnoli CRC32C (provided by core/dmc_crc32c.c) */
dmc_u32 dmc_crc32c(dmc_u32 seed, const void *data, dmc_size_t len);

#ifdef __cplusplus
}
#endif

#endif /* DMCACHE_PAL_H */
