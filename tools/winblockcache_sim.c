/*
 * winblockcache - Portable Workload Simulator & Benchmark CLI (winblockcache_sim)
 *
 * Runs the exact same core dm-cache engine used by the Windows KMDF driver
 * against simulated slow (origin) and fast (cache + metadata) devices to
 * evaluate SMQ hit rates, writeback amplification, and crash recovery.
 */

#include "dmc_engine.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct sim_bdev {
    dmc_u8 *buf;
    dmc_u64 size;
    dmc_u64 reads;
    dmc_u64 writes;
    dmc_u64 flushes;
} sim_bdev_t;

static dmc_status_t sim_read(void *ctx, dmc_u64 off, void *dst, dmc_size_t len) {
    sim_bdev_t *d = (sim_bdev_t *)ctx;
    if (off > d->size || len > d->size - off) return DMC_ERR_INVALID;
    memcpy(dst, d->buf + off, len);
    d->reads++;
    return DMC_OK;
}

static dmc_status_t sim_write(void *ctx, dmc_u64 off, const void *src, dmc_size_t len) {
    sim_bdev_t *d = (sim_bdev_t *)ctx;
    if (off > d->size || len > d->size - off) return DMC_ERR_INVALID;
    memcpy(d->buf + off, src, len);
    d->writes++;
    return DMC_OK;
}

static dmc_status_t sim_flush(void *ctx) {
    sim_bdev_t *d = (sim_bdev_t *)ctx;
    d->flushes++;
    return DMC_OK;
}

static const dmc_bdev_ops_t g_sim_ops = {
    .read = sim_read,
    .write = sim_write,
    .flush = sim_flush,
    .discard = NULL
};

static dmc_u32 lcg_rand(dmc_u32 *s) {
    *s = (*s * 1664525U) + 1013904223U;
    return *s;
}

int main(int argc, char **argv) {
    dmc_mode_t mode = DMC_MODE_WRITEBACK;
    dmc_u32 block_size = DMC_DEFAULT_BLOCK_SIZE; /* 64 KiB */
    dmc_u32 origin_blocks = 512U;                /* 32 MiB origin */
    dmc_u32 cache_blocks = 64U;                  /* 4 MiB cache */
    dmc_u32 ops = 5000U;
    int i;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            ++i;
            if (strcmp(argv[i], "writethrough") == 0) mode = DMC_MODE_WRITETHROUGH;
            else if (strcmp(argv[i], "writeback") == 0) mode = DMC_MODE_WRITEBACK;
            else if (strcmp(argv[i], "passthrough") == 0) mode = DMC_MODE_PASSTHROUGH;
        } else if (strcmp(argv[i], "--ops") == 0 && i + 1 < argc) {
            ops = (dmc_u32)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--cache-blocks") == 0 && i + 1 < argc) {
            cache_blocks = (dmc_u32)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--origin-blocks") == 0 && i + 1 < argc) {
            origin_blocks = (dmc_u32)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0) {
            printf("Usage: winblockcache_sim [--mode writethrough|writeback|passthrough]\n"
                   "                   [--origin-blocks N] [--cache-blocks M] [--ops K]\n");
            return 0;
        }
    }

    sim_bdev_t om = {0}, cm = {0}, mm = {0};
    dmc_bdev_t od = {0}, cd = {0}, md = {0};

    om.size = (dmc_u64)origin_blocks * block_size;
    cm.size = (dmc_u64)cache_blocks * block_size;
    mm.size = dmc_meta_required_bytes(cache_blocks);

    om.buf = (dmc_u8 *)calloc(1U, (size_t)om.size);
    cm.buf = (dmc_u8 *)calloc(1U, (size_t)cm.size);
    mm.buf = (dmc_u8 *)calloc(1U, (size_t)mm.size);
    if (!om.buf || !cm.buf || !mm.buf) {
        fprintf(stderr, "Out of memory\n");
        return 1;
    }

    od.ctx = &om; od.ops = &g_sim_ops; od.size_bytes = om.size; od.sector_size = 4096U;
    cd.ctx = &cm; cd.ops = &g_sim_ops; cd.size_bytes = cm.size; cd.sector_size = 4096U;
    md.ctx = &mm; md.ops = &g_sim_ops; md.size_bytes = mm.size; md.sector_size = 4096U;

    dmc_config_t cfg;
    dmc_config_default(&cfg);
    cfg.block_size = block_size;
    cfg.mode = mode;
    cfg.format_metadata = DMC_TRUE;

    dmc_engine_t *eng = NULL;
    if (dmc_engine_create(&od, &cd, &md, &cfg, &eng) != DMC_OK) {
        fprintf(stderr, "Failed to create dm-cache engine\n");
        return 1;
    }

    /* Mixed 80/20 hot working set + periodic sequential scan pollution */
    dmc_u8 *io_buf = (dmc_u8 *)malloc(block_size);
    dmc_u32 rng = 0x12345678U;
    dmc_u32 hot_set = (cache_blocks * 3U) / 4U;
    if (hot_set == 0U) hot_set = 1U;
    dmc_u32 seq_cursor = hot_set + 10U;

    dmc_u64 t0 = dmc_pal_now_ms();
    for (dmc_u32 op = 0; op < ops; ++op) {
        dmc_u32 roll = lcg_rand(&rng) % 100U;
        dmc_u32 blk;
        dmc_bool is_write = ((lcg_rand(&rng) % 100U) < 30U) ? DMC_TRUE : DMC_FALSE;

        if (roll < 75U) {
            /* 75% hot working set */
            blk = lcg_rand(&rng) % hot_set;
        } else if (roll < 90U) {
            /* 15% sequential background scan */
            blk = seq_cursor++;
            if (seq_cursor >= origin_blocks) seq_cursor = hot_set + 10U;
        } else {
            /* 10% cold random tail */
            blk = lcg_rand(&rng) % origin_blocks;
        }

        if (is_write) {
            memset(io_buf, (int)(op & 0xFFU), block_size);
            dmc_engine_write(eng, (dmc_u64)blk * block_size, io_buf, block_size);
        } else {
            dmc_engine_read(eng, (dmc_u64)blk * block_size, io_buf, block_size);
        }
    }
    dmc_engine_flush(eng);
    dmc_u64 elapsed = dmc_pal_now_ms() - t0;

    dmc_stats_t st;
    dmc_engine_get_stats(eng, &st);

    double r_tot = (double)(st.read_hits + st.read_misses);
    double w_tot = (double)(st.write_hits + st.write_misses);
    printf("=== winblockcache Simulation Summary ===\n");
    printf("Mode            : %s\n",
           mode == DMC_MODE_WRITEBACK ? "writeback" :
           mode == DMC_MODE_WRITETHROUGH ? "writethrough" : "passthrough");
    printf("Geometry        : origin=%u blks (%.1f MiB), cache=%u blks (%.1f MiB), block=%u KiB\n",
           origin_blocks, (double)om.size / (1024.0 * 1024.0),
           cache_blocks, (double)cm.size / (1024.0 * 1024.0),
           block_size / 1024U);
    printf("Workload        : %u ops (75%% hot, 15%% seq scan, 10%% cold; 70%%R/30%%W) in %llu ms\n",
           ops, (unsigned long long)elapsed);
    printf("Read Hit Rate   : %.2f%% (%llu hits / %llu misses)\n",
           r_tot > 0 ? 100.0 * (double)st.read_hits / r_tot : 0.0,
           (unsigned long long)st.read_hits, (unsigned long long)st.read_misses);
    printf("Write Hit Rate  : %.2f%% (%llu hits / %llu misses)\n",
           w_tot > 0 ? 100.0 * (double)st.write_hits / w_tot : 0.0,
           (unsigned long long)st.write_hits, (unsigned long long)st.write_misses);
    printf("Cache Activity  : %u/%u used, %u dirty, %llu promotions, %llu demotions, %llu writebacks\n",
           st.used_blocks, st.cache_blocks, st.dirty_blocks,
           (unsigned long long)st.promotions, (unsigned long long)st.demotions,
           (unsigned long long)st.writebacks);
    printf("Backend I/O     : origin(R=%llu W=%llu) | cache(R=%llu W=%llu) | meta(W=%llu F=%llu)\n",
           (unsigned long long)om.reads, (unsigned long long)om.writes,
           (unsigned long long)cm.reads, (unsigned long long)cm.writes,
           (unsigned long long)mm.writes, (unsigned long long)mm.flushes);

    dmc_engine_writeback_batch(eng, 0U, NULL);
    dmc_engine_destroy(eng, DMC_TRUE);
    free(io_buf);
    free(om.buf);
    free(cm.buf);
    free(mm.buf);
    return 0;
}
