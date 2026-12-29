/*
 * winblockcache - Comprehensive Core Engine, Metadata, SMQ, and Crash-Recovery Tests
 */

#include "dmc_engine.h"
#include "dmc_metadata.h"
#include "dmc_smq.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define ASSERT_EQ(a, b) do { \
    unsigned long long _va = (unsigned long long)(a); \
    unsigned long long _vb = (unsigned long long)(b); \
    if (_va != _vb) { \
        fprintf(stderr, "FAIL %s:%d: %s (%llu) != %s (%llu)\n", \
                __FILE__, __LINE__, #a, _va, #b, _vb); \
        exit(1); \
    } \
} while (0)

/* ---------- In-Memory Simulated Block Device ---------- */

typedef struct mem_bdev {
    dmc_u8 *data;
    dmc_u64 size;
    dmc_u64 reads;
    dmc_u64 writes;
    dmc_u64 flushes;
    dmc_u64 discards;
    dmc_bool enforce_page_align;
} mem_bdev_t;

static dmc_status_t mem_read(void *ctx, dmc_u64 off, void *buf, dmc_size_t len) {
    mem_bdev_t *d = (mem_bdev_t *)ctx;
    if (off > d->size || len > d->size - off) {
        return DMC_ERR_INVALID;
    }
    if (d->enforce_page_align && ((off % DMC_META_PAGE_SIZE) != 0ULL || (len % DMC_META_PAGE_SIZE) != 0U)) {
        return DMC_ERR_INVALID;
    }
    memcpy(buf, d->data + off, len);
    d->reads++;
    return DMC_OK;
}

static dmc_status_t mem_write(void *ctx, dmc_u64 off, const void *buf, dmc_size_t len) {
    mem_bdev_t *d = (mem_bdev_t *)ctx;
    if (off > d->size || len > d->size - off) {
        return DMC_ERR_INVALID;
    }
    if (d->enforce_page_align && ((off % DMC_META_PAGE_SIZE) != 0ULL || (len % DMC_META_PAGE_SIZE) != 0U)) {
        return DMC_ERR_INVALID;
    }
    memcpy(d->data + off, buf, len);
    d->writes++;
    return DMC_OK;
}

static dmc_status_t mem_flush(void *ctx) {
    mem_bdev_t *d = (mem_bdev_t *)ctx;
    d->flushes++;
    return DMC_OK;
}

static dmc_status_t mem_discard(void *ctx, dmc_u64 off, dmc_size_t len) {
    mem_bdev_t *d = (mem_bdev_t *)ctx;
    if (off > d->size || len > d->size - off) {
        return DMC_ERR_INVALID;
    }
    memset(d->data + off, 0, len);
    d->discards++;
    return DMC_OK;
}

static const dmc_bdev_ops_t g_mem_ops = {
    .read = mem_read,
    .write = mem_write,
    .flush = mem_flush,
    .discard = mem_discard
};

static void mem_bdev_init(mem_bdev_t *m, dmc_bdev_t *bdev, dmc_u64 size, dmc_bool page_align) {
    memset(m, 0, sizeof(*m));
    m->data = (dmc_u8 *)calloc(1U, (size_t)size);
    ASSERT_TRUE(m->data != NULL);
    m->size = size;
    m->enforce_page_align = page_align;

    bdev->ctx = m;
    bdev->ops = &g_mem_ops;
    bdev->size_bytes = size;
    bdev->sector_size = 4096U;
}

static void mem_bdev_free(mem_bdev_t *m) {
    free(m->data);
    m->data = NULL;
}

/* ---------- Test 1: CRC32C standard Castagnoli test vector ---------- */
static void test_crc32c_known_vector(void) {
    const char *vec = "123456789";
    dmc_u32 crc = dmc_crc32c(0U, vec, 9U);
    ASSERT_EQ(crc, 0xE3069283U);
    printf("[PASS] test_crc32c_known_vector\n");
}

/* ---------- Test 2: Dual-bank metadata & torn-write crash fallback ---------- */
static void test_metadata_dual_bank_and_torn_write(void) {
    mem_bdev_t meta_mem;
    dmc_bdev_t meta_dev;
    dmc_meta_t *meta = NULL;
    dmc_disk_mapping_t m;
    dmc_u32 cblocks = 64U;
    dmc_u64 req = dmc_meta_required_bytes(cblocks);

    /* Enforce strict 4096B page alignment on metadata I/O (like raw Windows disks) */
    mem_bdev_init(&meta_mem, &meta_dev, req + 65536ULL, DMC_TRUE);

    ASSERT_EQ(dmc_meta_format(&meta_dev, 1024ULL, cblocks, DMC_MIN_BLOCK_SIZE,
                              DMC_MODE_WRITEBACK, &meta), DMC_OK);
    ASSERT_EQ(dmc_meta_generation(meta), 1ULL);

    /* Commit generation 2 with mapping cblock 3 -> oblock 42 (dirty) */
    ASSERT_EQ(dmc_meta_set_mapping(meta, 3U, 42ULL, DMC_TRUE), DMC_OK);
    ASSERT_EQ(dmc_meta_commit(meta, DMC_FALSE), DMC_OK);
    ASSERT_EQ(dmc_meta_generation(meta), 2ULL);

    /* Commit generation 3 with mapping cblock 7 -> oblock 99 (clean) */
    ASSERT_EQ(dmc_meta_set_mapping(meta, 7U, 99ULL, DMC_FALSE), DMC_OK);
    ASSERT_EQ(dmc_meta_commit(meta, DMC_TRUE), DMC_OK);
    ASSERT_EQ(dmc_meta_generation(meta), 3ULL);

    /* Close cleanly without extra commit */
    ASSERT_EQ(dmc_meta_close(meta, DMC_FALSE), DMC_OK);
    meta = NULL;

    /* Corrupt superblock slot for generation 3 (gen 3 -> slot 0 at offset 0) */
    meta_mem.data[16] ^= 0xFFU;

    /* Open must automatically fall back to generation 2 (slot 1) and flag unclean */
    ASSERT_EQ(dmc_meta_open(&meta_dev, 1024ULL, cblocks, DMC_MIN_BLOCK_SIZE, &meta), DMC_OK);
    ASSERT_TRUE(dmc_meta_was_unclean(meta));
    ASSERT_EQ(dmc_meta_get_mapping(meta, 3U, &m), DMC_OK);
    ASSERT_TRUE((m.flags & DMC_MAP_FLAG_VALID) != 0U);
    ASSERT_TRUE((m.flags & DMC_MAP_FLAG_DIRTY) != 0U);
    ASSERT_EQ(m.oblock, 42ULL);

    /* cblock 7 from torn gen 3 should NOT be present */
    ASSERT_EQ(dmc_meta_get_mapping(meta, 7U, &m), DMC_OK);
    ASSERT_EQ(m.flags & DMC_MAP_FLAG_VALID, 0U);

    ASSERT_EQ(dmc_meta_close(meta, DMC_TRUE), DMC_OK);

    /* Now test bank-level corruption: open writes a new gen, commit another, then corrupt newer bank */
    ASSERT_EQ(dmc_meta_open(&meta_dev, 1024ULL, cblocks, DMC_MIN_BLOCK_SIZE, &meta), DMC_OK);
    ASSERT_TRUE(!dmc_meta_was_unclean(meta));
    ASSERT_EQ(dmc_meta_set_mapping(meta, 10U, 500ULL, DMC_FALSE), DMC_OK);
    ASSERT_EQ(dmc_meta_commit(meta, DMC_TRUE), DMC_OK);
    {
        /* Determine which bank the latest superblock points to and corrupt a byte in it */
        dmc_u64 gen = dmc_meta_generation(meta);
        dmc_u64 sb_off = (gen & 1ULL) ? 0ULL : (dmc_u64)DMC_META_PAGE_SIZE;
        dmc_disk_superblock_t sb;
        memcpy(&sb, meta_mem.data + sb_off, sizeof(sb));
        dmc_u64 bad_bank_off = (sb.active_bank == 0U) ? sb.bank0_offset : sb.bank1_offset;
        ASSERT_EQ(dmc_meta_close(meta, DMC_FALSE), DMC_OK);
        meta = NULL;

        meta_mem.data[bad_bank_off + 32] ^= 0x5AU;

        /* Open detects bank CRC mismatch and falls back to the previous generation */
        ASSERT_EQ(dmc_meta_open(&meta_dev, 1024ULL, cblocks, DMC_MIN_BLOCK_SIZE, &meta), DMC_OK);
        ASSERT_TRUE(dmc_meta_was_unclean(meta));
        ASSERT_EQ(dmc_meta_get_mapping(meta, 10U, &m), DMC_OK);
        ASSERT_EQ(m.flags & DMC_MAP_FLAG_VALID, 0U);
        ASSERT_EQ(dmc_meta_close(meta, DMC_TRUE), DMC_OK);
    }

    mem_bdev_free(&meta_mem);
    printf("[PASS] test_metadata_dual_bank_and_torn_write\n");
}

/* ---------- Test 3: Writethrough, unaligned spans, and tail-sector bypass ---------- */
static void test_writethrough_basic_and_unaligned(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE; /* 32 KiB */
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st;
    dmc_u8 *wbuf, *rbuf;
    dmc_size_t span_len = (dmc_size_t)bs * 2U + 7777U;
    dmc_u64 span_off = 12345ULL;
    dmc_size_t i;

    /* Origin has 32 full blocks + 8192-byte tail to test non-block-aligned partition sizes */
    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 32ULL + 8192ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 8ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(8U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITETHROUGH;
    cfg.format_metadata = DMC_TRUE;

    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    wbuf = (dmc_u8 *)malloc(span_len);
    rbuf = (dmc_u8 *)malloc(span_len);
    for (i = 0; i < span_len; ++i) {
        wbuf[i] = (dmc_u8)((i * 131U + 17U) & 0xFFU);
    }

    ASSERT_EQ(dmc_engine_write(eng, span_off, wbuf, span_len), DMC_OK);

    /* Writethrough guarantee: origin already holds exact written bytes */
    ASSERT_EQ(memcmp(orig_m.data + span_off, wbuf, span_len), 0);

    /* Reading back should hit cache without touching origin */
    dmc_u64 orig_reads_before = orig_m.reads;
    ASSERT_EQ(dmc_engine_read(eng, span_off, rbuf, span_len), DMC_OK);
    ASSERT_EQ(memcmp(rbuf, wbuf, span_len), 0);
    ASSERT_EQ(orig_m.reads, orig_reads_before);

    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 0U);
    ASSERT_TRUE(st.read_hits >= 3ULL);

    /* Tail-region read/write beyond last full block */
    dmc_u64 tail_off = (dmc_u64)bs * 32ULL + 512ULL;
    dmc_u8 tail_w[1024], tail_r[1024];
    memset(tail_w, 0xAB, sizeof(tail_w));
    ASSERT_EQ(dmc_engine_write(eng, tail_off, tail_w, sizeof(tail_w)), DMC_OK);
    ASSERT_EQ(dmc_engine_read(eng, tail_off, tail_r, sizeof(tail_r)), DMC_OK);
    ASSERT_EQ(memcmp(tail_w, tail_r, sizeof(tail_w)), 0);

    free(wbuf);
    free(rbuf);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_writethrough_basic_and_unaligned\n");
}

/* ---------- Test 4: Writeback mode, Cleaner drain, and Mode transitions ---------- */
static void test_writeback_dirty_and_cleaner(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st;
    dmc_u8 *blk = (dmc_u8 *)malloc(bs);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(bs);
    dmc_u32 b;
    dmc_u32 flushed = 0U;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 64ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 16ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(16U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 0U; /* Disable eager flush so we can inspect dirty blocks */
    cfg.format_metadata = DMC_TRUE;

    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    /* Write 6 full blocks: zero origin writes should occur */
    dmc_u64 orig_writes_before = orig_m.writes;
    for (b = 0; b < 6U; ++b) {
        memset(blk, (int)(0x30 + b), bs);
        ASSERT_EQ(dmc_engine_write(eng, (dmc_u64)b * bs, blk, bs), DMC_OK);
    }
    ASSERT_EQ(orig_m.writes, orig_writes_before);

    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 6U);

    /* Switch policy to CLEANER: new misses must NOT promote */
    ASSERT_EQ(dmc_engine_set_policy(eng, DMC_POLICY_CLEANER), DMC_OK);
    memset(blk, 0xEE, bs);
    ASSERT_EQ(dmc_engine_write(eng, (dmc_u64)20U * bs, blk, bs), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 6U); /* Block 20 went straight to origin */
    ASSERT_EQ(orig_m.data[20U * bs], 0xEEU);

    /* Drain 2 dirty blocks */
    ASSERT_EQ(dmc_engine_writeback_batch(eng, 2U, &flushed), DMC_OK);
    ASSERT_EQ(flushed, 2U);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 4U);

    /* Switching mode to WRITETHROUGH must automatically flush remaining 4 dirty blocks */
    ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_WRITETHROUGH), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 0U);

    /* Verify all 6 blocks are now persisted on origin */
    for (b = 0; b < 6U; ++b) {
        memset(blk, (int)(0x30 + b), bs);
        ASSERT_EQ(memcmp(orig_m.data + (dmc_u64)b * bs, blk, bs), 0);
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)b * bs, rbuf, bs), DMC_OK);
        ASSERT_EQ(memcmp(rbuf, blk, bs), 0);
    }

    free(blk);
    free(rbuf);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_writeback_dirty_and_cleaner\n");
}

/* ---------- Test 5: Passthrough invalidates stale cache entries ---------- */
static void test_passthrough_invalidation(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_u8 *w1 = (dmc_u8 *)malloc(bs);
    dmc_u8 *w2 = (dmc_u8 *)malloc(bs);
    dmc_u8 *r  = (dmc_u8 *)malloc(bs);

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 16ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 4ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(4U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITETHROUGH;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    memset(w1, 0x11, bs);
    memset(w2, 0x22, bs);
    ASSERT_EQ(dmc_engine_write(eng, 0ULL, w1, bs), DMC_OK);

    /* Switch to passthrough and overwrite block 0 */
    ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_PASSTHROUGH), DMC_OK);
    ASSERT_EQ(dmc_engine_write(eng, 0ULL, w2, bs), DMC_OK);

    /* Switch back to writethrough: must NOT read stale 0x11 from cache! */
    ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_WRITETHROUGH), DMC_OK);
    ASSERT_EQ(dmc_engine_read(eng, 0ULL, r, bs), DMC_OK);
    ASSERT_EQ(memcmp(r, w2, bs), 0);

    free(w1);
    free(w2);
    free(r);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_passthrough_invalidation\n");
}

/* ---------- Test 6: SMQ Hotspot protection against sequential scans ---------- */
static void test_smq_hotspot_vs_sequential_scan(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st_before, st_after;
    dmc_u8 *buf = (dmc_u8 *)malloc(bs);
    dmc_u32 i, round;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 256ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 16ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(16U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITETHROUGH;
    cfg.sequential_threshold = 8U;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    /* Warm up 12 hot blocks repeatedly so their SMQ levels climb */
    for (round = 0; round < 6U; ++round) {
        for (i = 0; i < 12U; ++i) {
            ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, buf, bs), DMC_OK);
        }
    }

    /* Stream a 128-block sequential scan across blocks 64..191 */
    for (i = 64U; i < 192U; ++i) {
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, buf, bs), DMC_OK);
    }

    /* Now re-read our 12 hot blocks: all 12 must STILL be resident (100% hit rate!) */
    ASSERT_EQ(dmc_engine_get_stats(eng, &st_before), DMC_OK);
    for (i = 0; i < 12U; ++i) {
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, buf, bs), DMC_OK);
    }
    ASSERT_EQ(dmc_engine_get_stats(eng, &st_after), DMC_OK);
    ASSERT_EQ(st_after.read_hits - st_before.read_hits, 12ULL);

    /* Now repeatedly hammer a NEW hot set (blocks 200..203): they MUST promote and evict cold entries */
    for (round = 0; round < 15U; ++round) {
        for (i = 200U; i < 204U; ++i) {
            ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, buf, bs), DMC_OK);
        }
    }
    ASSERT_EQ(dmc_engine_get_stats(eng, &st_before), DMC_OK);
    for (i = 200U; i < 204U; ++i) {
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, buf, bs), DMC_OK);
    }
    ASSERT_EQ(dmc_engine_get_stats(eng, &st_after), DMC_OK);
    ASSERT_EQ(st_after.read_hits - st_before.read_hits, 4ULL);

    free(buf);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_smq_hotspot_vs_sequential_scan\n");
}

/* ---------- Test 7: Dirty victim eviction preserves all data ---------- */
static void test_dirty_victim_eviction_writeback(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st;
    dmc_u8 *blk = (dmc_u8 *)malloc(bs);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(bs);
    dmc_u32 i, round;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 32ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 8ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(8U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 0U; /* Keep all 8 slots dirty to force dirty victim eviction */
    cfg.sequential_threshold = 0U;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    /* Fill all 8 cache blocks with dirty data for oblocks 0..7 */
    for (i = 0; i < 8U; ++i) {
        memset(blk, (int)(0xA0 + i), bs);
        ASSERT_EQ(dmc_engine_write(eng, (dmc_u64)i * bs, blk, bs), DMC_OK);
    }
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 8U);

    /* Repeatedly access oblocks 16..19 to force eviction of dirty victims */
    for (round = 0; round < 6U; ++round) {
        for (i = 16U; i < 20U; ++i) {
            memset(blk, (int)(0x50 + i), bs);
            ASSERT_EQ(dmc_engine_write(eng, (dmc_u64)i * bs, blk, bs), DMC_OK);
        }
    }

    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_TRUE(st.writebacks >= 4ULL);
    ASSERT_TRUE(st.demotions >= 4ULL);

    /* Verify EVERY written block (0..7 and 16..19) reads back exact data! */
    for (i = 0; i < 8U; ++i) {
        memset(blk, (int)(0xA0 + i), bs);
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, rbuf, bs), DMC_OK);
        ASSERT_EQ(memcmp(rbuf, blk, bs), 0);
    }
    for (i = 16U; i < 20U; ++i) {
        memset(blk, (int)(0x50 + i), bs);
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)i * bs, rbuf, bs), DMC_OK);
        ASSERT_EQ(memcmp(rbuf, blk, bs), 0);
    }

    free(blk);
    free(rbuf);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_dirty_victim_eviction_writeback\n");
}

/* ---------- Test 8: TRIM / Discard semantics ---------- */
static void test_discard_trim_semantics(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st;
    dmc_u8 *blk = (dmc_u8 *)malloc(bs);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(bs);
    dmc_u32 i;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 16ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 8ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(8U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 0U;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    /* Write dirty block 2 and block 3 */
    memset(blk, 0x77, bs);
    ASSERT_EQ(dmc_engine_write(eng, 2ULL * bs, blk, bs), DMC_OK);
    ASSERT_EQ(dmc_engine_write(eng, 3ULL * bs, blk, bs), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 2U);

    /* Full-block discard on block 2 frees dirty cache block without writeback */
    ASSERT_EQ(dmc_engine_discard(eng, 2ULL * bs, bs), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 1U);
    ASSERT_EQ(st.used_blocks, 1U);
    ASSERT_EQ(st.writebacks, 0ULL);

    /* Partial-block discard on middle of block 3 zeroes only that slice */
    ASSERT_EQ(dmc_engine_discard(eng, 3ULL * bs + 4096ULL, 4096U), DMC_OK);
    ASSERT_EQ(dmc_engine_read(eng, 3ULL * bs, rbuf, bs), DMC_OK);
    for (i = 0; i < bs; ++i) {
        dmc_u8 expect = (i >= 4096U && i < 8192U) ? 0x00U : 0x77U;
        ASSERT_EQ(rbuf[i], expect);
    }

    free(blk);
    free(rbuf);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_discard_trim_semantics\n");
}

/* ---------- Test 9: Unclean crash (BSOD/power loss) recovery in writeback mode ---------- */
static void test_crash_recovery_writeback(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_stats_t st;
    dmc_u8 *blk = (dmc_u8 *)malloc(bs);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(bs);
    dmc_u32 i;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 32ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 8ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(8U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 0U;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    for (i = 0; i < 5U; ++i) {
        memset(blk, (int)(0xC0 + i), bs);
        ASSERT_EQ(dmc_engine_write(eng, (dmc_u64)(i * 3U) * bs, blk, bs), DMC_OK);
    }

    /* Flush barrier commits dirty mappings atomically */
    ASSERT_EQ(dmc_engine_flush(eng), DMC_OK);

    /* Simulate sudden power loss / BSOD (clean_shutdown = DMC_FALSE) */
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_FALSE), DMC_OK);
    eng = NULL;

    /* Origin still does NOT have the dirty blocks yet */
    ASSERT_EQ(orig_m.data[0], 0U);

    /* Re-mount existing metadata: must recover all 5 dirty blocks intact! */
    cfg.format_metadata = DMC_FALSE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.recovered_from_crash, 1U);
    ASSERT_EQ(st.dirty_blocks, 5U);

    for (i = 0; i < 5U; ++i) {
        memset(blk, (int)(0xC0 + i), bs);
        ASSERT_EQ(dmc_engine_read(eng, (dmc_u64)(i * 3U) * bs, rbuf, bs), DMC_OK);
        ASSERT_EQ(memcmp(rbuf, blk, bs), 0);
    }

    /* Cleanly flush and shut down */
    ASSERT_EQ(dmc_engine_writeback_batch(eng, 0U, NULL), DMC_OK);
    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);

    /* Verify origin now holds all 5 recovered blocks */
    for (i = 0; i < 5U; ++i) {
        memset(blk, (int)(0xC0 + i), bs);
        ASSERT_EQ(memcmp(orig_m.data + (dmc_u64)(i * 3U) * bs, blk, bs), 0);
    }

    free(blk);
    free(rbuf);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_crash_recovery_writeback\n");
}

/* ---------- Test 10: Randomized Byte-for-Byte Oracle Stress Test ---------- */
static dmc_u32 rng_next(dmc_u32 *state) {
    dmc_u32 x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void test_randomized_oracle_stress(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE; /* 32 KiB */
    const dmc_u64 orig_size = (dmc_u64)bs * 40ULL + 4096ULL;
    const dmc_u32 cache_blks = 10U;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    dmc_u8 *oracle = (dmc_u8 *)calloc(1U, (size_t)orig_size);
    dmc_u8 *wbuf = (dmc_u8 *)malloc(bs * 3U);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(bs * 3U);
    dmc_u32 seed = 0xDEADBEEFU;
    int step;

    ASSERT_TRUE(oracle && wbuf && rbuf);

    mem_bdev_init(&orig_m, &orig_d, orig_size, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * cache_blks, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(cache_blks), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 80U;
    cfg.sequential_threshold = 12U;
    cfg.sync_metadata_writes = DMC_TRUE;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    for (step = 0; step < 1500; ++step) {
        dmc_u32 op = rng_next(&seed) % 100U;
        dmc_u64 off = (dmc_u64)(rng_next(&seed) % (orig_size - 1ULL));
        dmc_size_t max_len = (dmc_size_t)(orig_size - off);
        dmc_size_t len = (dmc_size_t)(1U + (rng_next(&seed) % (bs * 2U + 1024U)));
        if (len > max_len) {
            len = max_len;
        }

        if (op < 45U) {
            /* Random write */
            dmc_size_t j;
            dmc_u8 base = (dmc_u8)(rng_next(&seed) & 0xFFU);
            for (j = 0; j < len; ++j) {
                wbuf[j] = (dmc_u8)(base ^ (dmc_u8)(j * 31U));
            }
            ASSERT_EQ(dmc_engine_write(eng, off, wbuf, len), DMC_OK);
            memcpy(oracle + off, wbuf, len);
        } else if (op < 85U) {
            /* Random read + byte-for-byte oracle check */
            ASSERT_EQ(dmc_engine_read(eng, off, rbuf, len), DMC_OK);
            if (memcmp(rbuf, oracle + off, len) != 0) {
                fprintf(stderr, "ORACLE MISMATCH at step=%d off=%llu len=%zu\n",
                        step, (unsigned long long)off, len);
                exit(1);
            }
        } else if (op < 90U) {
            /* Discard */
            ASSERT_EQ(dmc_engine_discard(eng, off, len), DMC_OK);
            memset(oracle + off, 0, len);
        } else if (op < 94U) {
            /* Mode switch */
            dmc_mode_t modes[3] = { DMC_MODE_WRITETHROUGH, DMC_MODE_WRITEBACK, DMC_MODE_PASSTHROUGH };
            dmc_mode_t m = modes[rng_next(&seed) % 3U];
            ASSERT_EQ(dmc_engine_set_mode(eng, m), DMC_OK);
            cfg.mode = m;
        } else if (op < 97U) {
            /* Flush + writeback batch */
            ASSERT_EQ(dmc_engine_writeback_batch(eng, 3U, NULL), DMC_OK);
            ASSERT_EQ(dmc_engine_flush(eng), DMC_OK);
        } else {
            /* Simulated crash & reopen! (sync_metadata_writes=true guarantees durability) */
            ASSERT_EQ(dmc_engine_flush(eng), DMC_OK);
            ASSERT_EQ(dmc_engine_destroy(eng, DMC_FALSE), DMC_OK);
            cfg.format_metadata = DMC_FALSE;
            ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);
        }
    }

    /* Final full-device byte-for-byte comparison */
    {
        dmc_u8 *full_read = (dmc_u8 *)malloc((size_t)orig_size);
        ASSERT_TRUE(full_read != NULL);
        ASSERT_EQ(dmc_engine_read(eng, 0ULL, full_read, (dmc_size_t)orig_size), DMC_OK);
        ASSERT_EQ(memcmp(full_read, oracle, (size_t)orig_size), 0);
        free(full_read);
    }

    /* Flush all dirty blocks and verify raw origin matches oracle byte-for-byte */
    ASSERT_EQ(dmc_engine_writeback_batch(eng, 0U, NULL), DMC_OK);
    ASSERT_EQ(memcmp(orig_m.data, oracle, (size_t)orig_size), 0);

    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    free(oracle);
    free(wbuf);
    free(rbuf);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_randomized_oracle_stress (1500 ops verified byte-for-byte)\n");
}

/* ---------- Test 11: Win32 Multi-Threaded Concurrent I/O + Live Mode-Toggle Stress ---------- */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef struct mt_worker_ctx {
    dmc_engine_t *eng;
    dmc_u32       block_size;
    dmc_u32       worker_id;
    dmc_u32       num_blocks;
    volatile LONG *stop_flag;
    volatile LONG *errors;
} mt_worker_ctx_t;

static DWORD WINAPI mt_io_worker(LPVOID param) {
    mt_worker_ctx_t *w = (mt_worker_ctx_t *)param;
    dmc_u8 *wbuf = (dmc_u8 *)malloc(w->block_size);
    dmc_u8 *rbuf = (dmc_u8 *)malloc(w->block_size);
    dmc_u32 iter;

    if (!wbuf || !rbuf) {
        InterlockedIncrement(w->errors);
        free(wbuf);
        free(rbuf);
        return 1;
    }

    /* Each worker owns a disjoint stripe of 4 origin blocks to verify zero cross-thread corruption */
    for (iter = 0; iter < 120U && InterlockedCompareExchange(w->stop_flag, 0, 0) == 0; ++iter) {
        dmc_u32 blk = (w->worker_id * 4U) + (iter % 4U);
        dmc_u8 pattern = (dmc_u8)((w->worker_id * 41U + iter * 7U) & 0xFFU);
        memset(wbuf, pattern, w->block_size);

        if (dmc_engine_write(w->eng, (dmc_u64)blk * w->block_size, wbuf, w->block_size) != DMC_OK) {
            InterlockedIncrement(w->errors);
            break;
        }
        if (dmc_engine_read(w->eng, (dmc_u64)blk * w->block_size, rbuf, w->block_size) != DMC_OK) {
            InterlockedIncrement(w->errors);
            break;
        }
        if (memcmp(wbuf, rbuf, w->block_size) != 0) {
            InterlockedIncrement(w->errors);
            break;
        }
    }

    free(wbuf);
    free(rbuf);
    return 0;
}

static void test_win32_concurrent_live_toggle(void) {
    const dmc_u32 bs = DMC_MIN_BLOCK_SIZE;
    mem_bdev_t orig_m, cache_m, meta_m;
    dmc_bdev_t orig_d, cache_d, meta_d;
    dmc_config_t cfg;
    dmc_engine_t *eng = NULL;
    HANDLE threads[4];
    mt_worker_ctx_t ctxs[4];
    volatile LONG stop_flag = 0;
    volatile LONG errors = 0;
    dmc_stats_t st;
    int t;

    mem_bdev_init(&orig_m, &orig_d, (dmc_u64)bs * 32ULL, DMC_FALSE);
    mem_bdev_init(&cache_m, &cache_d, (dmc_u64)bs * 8ULL, DMC_FALSE);
    mem_bdev_init(&meta_m, &meta_d, dmc_meta_required_bytes(8U), DMC_TRUE);

    dmc_config_default(&cfg);
    cfg.block_size = bs;
    cfg.mode = DMC_MODE_WRITEBACK;
    cfg.dirty_high_watermark = 60U;
    cfg.format_metadata = DMC_TRUE;
    ASSERT_EQ(dmc_engine_create(&orig_d, &cache_d, &meta_d, &cfg, &eng), DMC_OK);

    for (t = 0; t < 4; ++t) {
        ctxs[t].eng = eng;
        ctxs[t].block_size = bs;
        ctxs[t].worker_id = (dmc_u32)t;
        ctxs[t].num_blocks = 32U;
        ctxs[t].stop_flag = &stop_flag;
        ctxs[t].errors = &errors;
        threads[t] = CreateThread(NULL, 0, mt_io_worker, &ctxs[t], 0, NULL);
        ASSERT_TRUE(threads[t] != NULL);
    }

    /* Toggle modes live (writeback -> passthrough -> writethrough -> writeback) while 4 threads hammer I/O */
    for (t = 0; t < 6; ++t) {
        Sleep(5);
        ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_PASSTHROUGH), DMC_OK);
        ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
        ASSERT_EQ(st.dirty_blocks, 0U);
        Sleep(3);
        ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_WRITETHROUGH), DMC_OK);
        Sleep(3);
        ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_WRITEBACK), DMC_OK);
    }

    WaitForMultipleObjects(4, threads, TRUE, INFINITE);
    for (t = 0; t < 4; ++t) {
        CloseHandle(threads[t]);
    }
    ASSERT_EQ(errors, 0);

    /* Final live detach simulation: switch to passthrough and verify 0 dirty blocks */
    ASSERT_EQ(dmc_engine_set_mode(eng, DMC_MODE_PASSTHROUGH), DMC_OK);
    ASSERT_EQ(dmc_engine_get_stats(eng, &st), DMC_OK);
    ASSERT_EQ(st.dirty_blocks, 0U);

    ASSERT_EQ(dmc_engine_destroy(eng, DMC_TRUE), DMC_OK);
    mem_bdev_free(&orig_m);
    mem_bdev_free(&cache_m);
    mem_bdev_free(&meta_m);
    printf("[PASS] test_win32_concurrent_live_toggle (4 threads + live WB/PT/WT switches)\n");
}

int main(void) {
    printf("Running winblockcache Windows core test suite...\n");
    test_crc32c_known_vector();
    test_metadata_dual_bank_and_torn_write();
    test_writethrough_basic_and_unaligned();
    test_writeback_dirty_and_cleaner();
    test_passthrough_invalidation();
    test_smq_hotspot_vs_sequential_scan();
    test_dirty_victim_eviction_writeback();
    test_discard_trim_semantics();
    test_crash_recovery_writeback();
    test_randomized_oracle_stress();
    test_win32_concurrent_live_toggle();
    printf("All 11 test suites PASSED!\n");
    return 0;
}
