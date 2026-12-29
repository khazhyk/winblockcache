/*
 * winblockcache - Portable User-Mode Platform Abstraction Layer
 *
 * Implements dmcache_pal.h for Linux/POSIX and Windows user-mode builds
 * (used by the test suite and the winblockcache_sim simulator/benchmark CLI).
 */

#include "dmcache_pal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct dmc_mutex {
    CRITICAL_SECTION cs;
};
#else
#include <pthread.h>
#include <time.h>
struct dmc_mutex {
    pthread_mutex_t mtx;
};
#endif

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
#ifdef _WIN32
    InitializeCriticalSection(&m->cs);
#else
    if (pthread_mutex_init(&m->mtx, NULL) != 0) {
        free(m);
        return NULL;
    }
#endif
    return m;
}

void dmc_pal_mutex_destroy(dmc_mutex_t *mtx) {
    if (!mtx) {
        return;
    }
#ifdef _WIN32
    DeleteCriticalSection(&mtx->cs);
#else
    pthread_mutex_destroy(&mtx->mtx);
#endif
    free(mtx);
}

void dmc_pal_mutex_lock(dmc_mutex_t *mtx) {
    if (!mtx) {
        return;
    }
#ifdef _WIN32
    EnterCriticalSection(&mtx->cs);
#else
    pthread_mutex_lock(&mtx->mtx);
#endif
}

void dmc_pal_mutex_unlock(dmc_mutex_t *mtx) {
    if (!mtx) {
        return;
    }
#ifdef _WIN32
    LeaveCriticalSection(&mtx->cs);
#else
    pthread_mutex_unlock(&mtx->mtx);
#endif
}

dmc_u64 dmc_pal_now_ms(void) {
#ifdef _WIN32
    return (dmc_u64)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (dmc_u64)ts.tv_sec * 1000ULL + (dmc_u64)(ts.tv_nsec / 1000000L);
#endif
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
