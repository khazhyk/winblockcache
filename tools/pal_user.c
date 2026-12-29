/*
 * winblockcache - Windows User-Mode Platform Abstraction Layer (Win32)
 *
 * Implements dmcache_pal.h for Windows MSVC user-mode builds
 * (test_winblockcache.exe and winblockcache_sim.exe).
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "dmcache_pal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct dmc_mutex {
    CRITICAL_SECTION cs;
};

static dmc_log_level_t g_min_log_level = DMC_LOG_WARN;

void dmc_pal_set_log_level(dmc_log_level_t level) {
    g_min_log_level = level;
}

void *dmc_pal_alloc(dmc_size_t size) {
    return malloc(size ? size : 1U);
}

void *dmc_pal_zalloc(dmc_size_t size) {
    return calloc(1U, size ? size : 1U);
}

void dmc_pal_free(void *ptr) {
    free(ptr);
}

void *dmc_pal_memcpy(void *dst, const void *src, dmc_size_t len) {
    return memcpy(dst, src, len);
}

void *dmc_pal_memset(void *dst, int val, dmc_size_t len) {
    return memset(dst, val, len);
}

int dmc_pal_memcmp(const void *a, const void *b, dmc_size_t len) {
    return memcmp(a, b, len);
}

dmc_mutex_t *dmc_pal_mutex_create(void) {
    dmc_mutex_t *m = (dmc_mutex_t *)calloc(1U, sizeof(*m));
    if (!m) {
        return NULL;
    }
    InitializeCriticalSection(&m->cs);
    return m;
}

void dmc_pal_mutex_destroy(dmc_mutex_t *mtx) {
    if (!mtx) {
        return;
    }
    DeleteCriticalSection(&mtx->cs);
    free(mtx);
}

void dmc_pal_mutex_lock(dmc_mutex_t *mtx) {
    if (mtx) {
        EnterCriticalSection(&mtx->cs);
    }
}

void dmc_pal_mutex_unlock(dmc_mutex_t *mtx) {
    if (mtx) {
        LeaveCriticalSection(&mtx->cs);
    }
}

dmc_u64 dmc_pal_now_ms(void) {
    return (dmc_u64)GetTickCount64();
}

void dmc_pal_log(dmc_log_level_t level, const char *fmt, ...) {
    static const char *names[] = { "ERROR", "WARN", "INFO", "DEBUG" };
    va_list args;
    if (level > g_min_log_level) {
        return;
    }
    fprintf(stderr, "[winblockcache %s] ", names[level <= DMC_LOG_DEBUG ? level : DMC_LOG_DEBUG]);
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fprintf(stderr, "\n");
}
