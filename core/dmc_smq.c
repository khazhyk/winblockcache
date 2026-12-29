/*
 * winblockcache - Stochastic Multi-Queue (SMQ) & Cleaner Policy Implementation
 *
 * Preallocated, O(1) hot-path multi-queue cache replacement policy modeled on
 * Linux dm-cache's SMQ (dm-cache-policy-smq.c). Zero heap allocations occur
 * during I/O lookup/promotion/eviction, making it safe for kernel-mode paths.
 */

#include "dmc_smq.h"

#define SMQ_NONE 0xFFFFFFFFU

typedef enum smq_queue_kind {
    SMQ_Q_NONE    = 0,
    SMQ_Q_FREE    = 1,
    SMQ_Q_CLEAN   = 2,
    SMQ_Q_DIRTY   = 3,
    SMQ_Q_SHADOW  = 4,
    SMQ_Q_HOTSPOT = 5
} smq_queue_kind_t;

typedef struct smq_entry {
    dmc_oblock_t key;       /* oblock (or hotspot index for hotspot entries) */
    dmc_u32 prev;           /* Doubly-linked list prev in MQ level */
    dmc_u32 next;           /* Doubly-linked list next in MQ level */
    dmc_u32 hash_next;      /* Chained hash bucket next */
    dmc_u32 hits;           /* Accumulated hit count */
    dmc_u8  level;          /* Current multi-queue level */
    dmc_u8  qkind;          /* smq_queue_kind_t */
    dmc_u8  reserved[2];
} smq_entry_t;

typedef struct smq_mq {
    dmc_u32 nr_levels;
    dmc_u32 count;
    dmc_u64 non_empty_mask; /* Bit L set iff level L is non-empty (up to 64 levels) */
    dmc_u32 head[DMC_SMQ_NR_CACHE_LEVELS]; /* LRU end (pop from head) */
    dmc_u32 tail[DMC_SMQ_NR_CACHE_LEVELS]; /* MRU end (push to tail) */
} smq_mq_t;

typedef struct smq_ht {
    dmc_u32 *buckets;
    dmc_u32 mask; /* nr_buckets - 1 (power of 2) */
} smq_ht_t;

typedef struct smq_seq_stream {
    dmc_oblock_t last_oblock;
    dmc_u32 run_len;
    dmc_u64 last_tick;
} smq_seq_stream_t;

struct dmc_smq {
    dmc_u32 cache_blocks;
    dmc_u32 shadow_cap;
    dmc_u32 hotspot_cap;
    dmc_u32 sequential_threshold;
    dmc_policy_type_t policy;

    /* Preallocated entry pools */
    smq_entry_t *cache_pool;   /* index == cblock */
    smq_entry_t *shadow_pool;
    smq_entry_t *hotspot_pool;

    /* Free stacks */
    dmc_u32 cache_free_head;
    dmc_u32 shadow_free_head;
    dmc_u32 hotspot_free_head;

    /* Multi-Queues */
    smq_mq_t clean_mq;
    smq_mq_t dirty_mq;
    smq_mq_t shadow_mq;
    smq_mq_t hotspot_mq;

    /* Hash Tables */
    smq_ht_t cache_ht;
    smq_ht_t shadow_ht;
    smq_ht_t hotspot_ht;

    /* Sequential scan detector */
    smq_seq_stream_t seq_streams[DMC_SMQ_SEQ_STREAMS];

    /* Periodic aging state */
    dmc_u64 tick;
    dmc_u32 age_period;
    dmc_u32 age_cursor;
};

/* ---------- Utility helpers ---------- */

static dmc_u32 next_pow2_u32(dmc_u32 v) {
    dmc_u32 p = 16U;
    while (p < v && p < 0x80000000U) {
        p <<= 1;
    }
    return p;
}

static dmc_u32 hash_u64(dmc_u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (dmc_u32)x;
}

static dmc_u32 lowest_set_bit_u64(dmc_u64 mask) {
    dmc_u32 idx = 0U;
    if (mask == 0ULL) {
        return SMQ_NONE;
    }
    while ((mask & 1ULL) == 0ULL) {
        mask >>= 1;
        idx++;
    }
    return idx;
}

/* ---------- Hash Table operations ---------- */

static dmc_status_t ht_init(smq_ht_t *ht, dmc_u32 min_buckets) {
    dmc_u32 nr = next_pow2_u32(min_buckets);
    dmc_u32 i;
    ht->buckets = (dmc_u32 *)dmc_pal_alloc((dmc_size_t)nr * sizeof(dmc_u32));
    if (!ht->buckets) {
        return DMC_ERR_NOMEM;
    }
    for (i = 0; i < nr; ++i) {
        ht->buckets[i] = SMQ_NONE;
    }
    ht->mask = nr - 1U;
    return DMC_OK;
}

static void ht_destroy(smq_ht_t *ht) {
    if (ht && ht->buckets) {
        dmc_pal_free(ht->buckets);
        ht->buckets = NULL;
    }
}

static dmc_u32 ht_find(const smq_ht_t *ht, const smq_entry_t *pool, dmc_oblock_t key) {
    dmc_u32 b = hash_u64(key) & ht->mask;
    dmc_u32 cur = ht->buckets[b];
    while (cur != SMQ_NONE) {
        if (pool[cur].key == key) {
            return cur;
        }
        cur = pool[cur].hash_next;
    }
    return SMQ_NONE;
}

static void ht_insert(smq_ht_t *ht, smq_entry_t *pool, dmc_u32 idx) {
    dmc_u32 b = hash_u64(pool[idx].key) & ht->mask;
    pool[idx].hash_next = ht->buckets[b];
    ht->buckets[b] = idx;
}

static void ht_remove(smq_ht_t *ht, smq_entry_t *pool, dmc_u32 idx) {
    dmc_u32 b = hash_u64(pool[idx].key) & ht->mask;
    dmc_u32 cur = ht->buckets[b];
    dmc_u32 prev = SMQ_NONE;
    while (cur != SMQ_NONE) {
        if (cur == idx) {
            if (prev == SMQ_NONE) {
                ht->buckets[b] = pool[cur].hash_next;
            } else {
                pool[prev].hash_next = pool[cur].hash_next;
            }
            pool[cur].hash_next = SMQ_NONE;
            return;
        }
        prev = cur;
        cur = pool[cur].hash_next;
    }
}

/* ---------- Multi-Queue operations ---------- */

static void mq_init(smq_mq_t *mq, dmc_u32 nr_levels) {
    dmc_u32 i;
    mq->nr_levels = nr_levels;
    mq->count = 0U;
    mq->non_empty_mask = 0ULL;
    for (i = 0; i < DMC_SMQ_NR_CACHE_LEVELS; ++i) {
        mq->head[i] = SMQ_NONE;
        mq->tail[i] = SMQ_NONE;
    }
}

static void mq_push_tail(smq_mq_t *mq, smq_entry_t *pool, dmc_u32 idx, dmc_u8 level, smq_queue_kind_t qkind) {
    dmc_u32 old_tail;
    if (level >= mq->nr_levels) {
        level = (dmc_u8)(mq->nr_levels - 1U);
    }
    pool[idx].level = level;
    pool[idx].qkind = (dmc_u8)qkind;
    pool[idx].next = SMQ_NONE;

    old_tail = mq->tail[level];
    pool[idx].prev = old_tail;
    if (old_tail == SMQ_NONE) {
        mq->head[level] = idx;
        mq->non_empty_mask |= (1ULL << level);
    } else {
        pool[old_tail].next = idx;
    }
    mq->tail[level] = idx;
    mq->count++;
}

static void mq_remove(smq_mq_t *mq, smq_entry_t *pool, dmc_u32 idx) {
    dmc_u8 lvl = pool[idx].level;
    dmc_u32 prev = pool[idx].prev;
    dmc_u32 next = pool[idx].next;

    if (prev == SMQ_NONE) {
        mq->head[lvl] = next;
    } else {
        pool[prev].next = next;
    }

    if (next == SMQ_NONE) {
        mq->tail[lvl] = prev;
    } else {
        pool[next].prev = prev;
    }

    if (mq->head[lvl] == SMQ_NONE) {
        mq->non_empty_mask &= ~(1ULL << lvl);
    }

    pool[idx].prev = SMQ_NONE;
    pool[idx].next = SMQ_NONE;
    pool[idx].qkind = (dmc_u8)SMQ_Q_NONE;
    mq->count--;
}

static dmc_u32 mq_peek_lru(const smq_mq_t *mq, dmc_u8 *out_level) {
    dmc_u32 lvl = lowest_set_bit_u64(mq->non_empty_mask);
    if (lvl == SMQ_NONE) {
        return SMQ_NONE;
    }
    if (out_level) {
        *out_level = (dmc_u8)lvl;
    }
    return mq->head[lvl];
}

static void mq_age_level(smq_mq_t *mq, smq_entry_t *pool, dmc_u32 lvl, smq_queue_kind_t qkind) {
    dmc_u32 idx;
    if (lvl == 0U || lvl >= mq->nr_levels) {
        return;
    }
    idx = mq->head[lvl];
    if (idx == SMQ_NONE) {
        return;
    }
    mq_remove(mq, pool, idx);
    mq_push_tail(mq, pool, idx, (dmc_u8)(lvl - 1U), qkind);
}

/* ---------- Free-list helpers ---------- */

static dmc_u32 free_pop(dmc_u32 *free_head, smq_entry_t *pool) {
    dmc_u32 idx = *free_head;
    if (idx == SMQ_NONE) {
        return SMQ_NONE;
    }
    *free_head = pool[idx].next;
    pool[idx].next = SMQ_NONE;
    pool[idx].prev = SMQ_NONE;
    pool[idx].qkind = (dmc_u8)SMQ_Q_NONE;
    return idx;
}

static void free_push(dmc_u32 *free_head, smq_entry_t *pool, dmc_u32 idx) {
    pool[idx].key = DMC_INVALID_OBLOCK;
    pool[idx].hits = 0U;
    pool[idx].level = 0U;
    pool[idx].qkind = (dmc_u8)SMQ_Q_FREE;
    pool[idx].prev = SMQ_NONE;
    pool[idx].hash_next = SMQ_NONE;
    pool[idx].next = *free_head;
    *free_head = idx;
}

/* ---------- Sequential detector & Hotspot tracker ---------- */

static dmc_bool smq_check_sequential(dmc_smq_t *smq, dmc_oblock_t oblock) {
    dmc_u32 i;
    dmc_u32 oldest_idx = 0U;
    dmc_u64 oldest_tick = (dmc_u64)(~0ULL);

    if (smq->sequential_threshold == 0U) {
        return DMC_FALSE;
    }

    for (i = 0; i < DMC_SMQ_SEQ_STREAMS; ++i) {
        smq_seq_stream_t *s = &smq->seq_streams[i];
        if (s->run_len > 0U && s->last_oblock + 1ULL == oblock) {
            s->last_oblock = oblock;
            s->run_len++;
            s->last_tick = smq->tick;
            return (s->run_len >= smq->sequential_threshold) ? DMC_TRUE : DMC_FALSE;
        }
        if (s->last_tick < oldest_tick) {
            oldest_tick = s->last_tick;
            oldest_idx = i;
        }
    }

    /* Start tracking a new stream in the stalest slot */
    smq->seq_streams[oldest_idx].last_oblock = oblock;
    smq->seq_streams[oldest_idx].run_len = 1U;
    smq->seq_streams[oldest_idx].last_tick = smq->tick;
    return DMC_FALSE;
}

static dmc_u8 smq_touch_hotspot(dmc_smq_t *smq, dmc_oblock_t oblock) {
    dmc_oblock_t hkey = oblock >> DMC_SMQ_HOTSPOT_SHIFT;
    dmc_u32 idx = ht_find(&smq->hotspot_ht, smq->hotspot_pool, hkey);
    dmc_u8 new_lvl;

    if (idx != SMQ_NONE) {
        mq_remove(&smq->hotspot_mq, smq->hotspot_pool, idx);
        smq->hotspot_pool[idx].hits++;
        new_lvl = smq->hotspot_pool[idx].level;
        if (new_lvl + 1U < DMC_SMQ_NR_HOTSPOT_LEVELS) {
            new_lvl++;
        }
        mq_push_tail(&smq->hotspot_mq, smq->hotspot_pool, idx, new_lvl, SMQ_Q_HOTSPOT);
        return new_lvl;
    }

    idx = free_pop(&smq->hotspot_free_head, smq->hotspot_pool);
    if (idx == SMQ_NONE) {
        idx = mq_peek_lru(&smq->hotspot_mq, NULL);
        if (idx == SMQ_NONE) {
            return 0U;
        }
        mq_remove(&smq->hotspot_mq, smq->hotspot_pool, idx);
        ht_remove(&smq->hotspot_ht, smq->hotspot_pool, idx);
    }

    smq->hotspot_pool[idx].key = hkey;
    smq->hotspot_pool[idx].hits = 1U;
    ht_insert(&smq->hotspot_ht, smq->hotspot_pool, idx);
    mq_push_tail(&smq->hotspot_mq, smq->hotspot_pool, idx, 0U, SMQ_Q_HOTSPOT);
    return 0U;
}

static dmc_u8 smq_touch_shadow(dmc_smq_t *smq, dmc_oblock_t oblock, dmc_u8 init_lvl) {
    dmc_u32 idx = ht_find(&smq->shadow_ht, smq->shadow_pool, oblock);
    dmc_u8 new_lvl;

    if (idx != SMQ_NONE) {
        mq_remove(&smq->shadow_mq, smq->shadow_pool, idx);
        smq->shadow_pool[idx].hits++;
        new_lvl = smq->shadow_pool[idx].level;
        if (new_lvl + 1U < DMC_SMQ_NR_SHADOW_LEVELS) {
            new_lvl++;
        }
        mq_push_tail(&smq->shadow_mq, smq->shadow_pool, idx, new_lvl, SMQ_Q_SHADOW);
        return new_lvl;
    }

    idx = free_pop(&smq->shadow_free_head, smq->shadow_pool);
    if (idx == SMQ_NONE) {
        idx = mq_peek_lru(&smq->shadow_mq, NULL);
        if (idx == SMQ_NONE) {
            return init_lvl;
        }
        mq_remove(&smq->shadow_mq, smq->shadow_pool, idx);
        ht_remove(&smq->shadow_ht, smq->shadow_pool, idx);
    }

    smq->shadow_pool[idx].key = oblock;
    smq->shadow_pool[idx].hits = 1U;
    ht_insert(&smq->shadow_ht, smq->shadow_pool, idx);
    mq_push_tail(&smq->shadow_mq, smq->shadow_pool, idx, init_lvl, SMQ_Q_SHADOW);
    return init_lvl;
}

static void smq_remove_shadow(dmc_smq_t *smq, dmc_oblock_t oblock) {
    dmc_u32 idx = ht_find(&smq->shadow_ht, smq->shadow_pool, oblock);
    if (idx != SMQ_NONE) {
        mq_remove(&smq->shadow_mq, smq->shadow_pool, idx);
        ht_remove(&smq->shadow_ht, smq->shadow_pool, idx);
        free_push(&smq->shadow_free_head, smq->shadow_pool, idx);
    }
}

static void smq_maybe_age(dmc_smq_t *smq) {
    dmc_u32 lvl;
    smq->tick++;
    if ((smq->tick % smq->age_period) != 0ULL) {
        return;
    }

    /* Rotate across upper levels to gently cool stale entries in O(1) */
    lvl = 1U + (smq->age_cursor % (DMC_SMQ_NR_CACHE_LEVELS - 1U));
    mq_age_level(&smq->clean_mq, smq->cache_pool, lvl, SMQ_Q_CLEAN);
    mq_age_level(&smq->dirty_mq, smq->cache_pool, lvl, SMQ_Q_DIRTY);
    mq_age_level(&smq->shadow_mq, smq->shadow_pool, lvl, SMQ_Q_SHADOW);
    mq_age_level(&smq->hotspot_mq, smq->hotspot_pool,
                 1U + (smq->age_cursor % (DMC_SMQ_NR_HOTSPOT_LEVELS - 1U)),
                 SMQ_Q_HOTSPOT);
    smq->age_cursor++;
}

/* ---------- Public API ---------- */

dmc_smq_t *dmc_smq_create(dmc_u32 cache_blocks,
                          dmc_u32 sequential_threshold,
                          dmc_policy_type_t initial_policy) {
    dmc_smq_t *smq;
    dmc_u32 i;

    if (cache_blocks == 0U) {
        return NULL;
    }

    smq = (dmc_smq_t *)dmc_pal_zalloc(sizeof(*smq));
    if (!smq) {
        return NULL;
    }

    smq->cache_blocks = cache_blocks;
    smq->shadow_cap = (cache_blocks > 64U) ? cache_blocks : 64U;
    smq->hotspot_cap = (cache_blocks / 4U > 64U) ? (cache_blocks / 4U) : 64U;
    smq->sequential_threshold = sequential_threshold;
    smq->policy = initial_policy;
    smq->age_period = (cache_blocks / 4U > 8U) ? (cache_blocks / 4U) : 8U;

    smq->cache_pool = (smq_entry_t *)dmc_pal_zalloc((dmc_size_t)smq->cache_blocks * sizeof(smq_entry_t));
    smq->shadow_pool = (smq_entry_t *)dmc_pal_zalloc((dmc_size_t)smq->shadow_cap * sizeof(smq_entry_t));
    smq->hotspot_pool = (smq_entry_t *)dmc_pal_zalloc((dmc_size_t)smq->hotspot_cap * sizeof(smq_entry_t));

    if (!smq->cache_pool || !smq->shadow_pool || !smq->hotspot_pool) {
        dmc_smq_destroy(smq);
        return NULL;
    }

    if (ht_init(&smq->cache_ht, smq->cache_blocks * 2U) != DMC_OK ||
        ht_init(&smq->shadow_ht, smq->shadow_cap * 2U) != DMC_OK ||
        ht_init(&smq->hotspot_ht, smq->hotspot_cap * 2U) != DMC_OK) {
        dmc_smq_destroy(smq);
        return NULL;
    }

    mq_init(&smq->clean_mq, DMC_SMQ_NR_CACHE_LEVELS);
    mq_init(&smq->dirty_mq, DMC_SMQ_NR_CACHE_LEVELS);
    mq_init(&smq->shadow_mq, DMC_SMQ_NR_SHADOW_LEVELS);
    mq_init(&smq->hotspot_mq, DMC_SMQ_NR_HOTSPOT_LEVELS);

    smq->cache_free_head = SMQ_NONE;
    for (i = smq->cache_blocks; i > 0U; --i) {
        free_push(&smq->cache_free_head, smq->cache_pool, i - 1U);
    }

    smq->shadow_free_head = SMQ_NONE;
    for (i = smq->shadow_cap; i > 0U; --i) {
        free_push(&smq->shadow_free_head, smq->shadow_pool, i - 1U);
    }

    smq->hotspot_free_head = SMQ_NONE;
    for (i = smq->hotspot_cap; i > 0U; --i) {
        free_push(&smq->hotspot_free_head, smq->hotspot_pool, i - 1U);
    }

    return smq;
}

void dmc_smq_destroy(dmc_smq_t *smq) {
    if (!smq) {
        return;
    }
    ht_destroy(&smq->cache_ht);
    ht_destroy(&smq->shadow_ht);
    ht_destroy(&smq->hotspot_ht);
    if (smq->cache_pool) dmc_pal_free(smq->cache_pool);
    if (smq->shadow_pool) dmc_pal_free(smq->shadow_pool);
    if (smq->hotspot_pool) dmc_pal_free(smq->hotspot_pool);
    dmc_pal_free(smq);
}

static void remove_from_cache_free_list(dmc_smq_t *smq, dmc_cblock_t target) {
    dmc_u32 cur = smq->cache_free_head;
    dmc_u32 prev = SMQ_NONE;
    while (cur != SMQ_NONE) {
        if (cur == target) {
            if (prev == SMQ_NONE) {
                smq->cache_free_head = smq->cache_pool[cur].next;
            } else {
                smq->cache_pool[prev].next = smq->cache_pool[cur].next;
            }
            smq->cache_pool[cur].next = SMQ_NONE;
            smq->cache_pool[cur].qkind = (dmc_u8)SMQ_Q_NONE;
            return;
        }
        prev = cur;
        cur = smq->cache_pool[cur].next;
    }
}

dmc_status_t dmc_smq_load_mapping(dmc_smq_t *smq,
                                  dmc_cblock_t cblock,
                                  dmc_oblock_t oblock,
                                  dmc_bool dirty,
                                  dmc_u32 hint) {
    dmc_u8 lvl;
    if (!smq || cblock >= smq->cache_blocks || oblock == DMC_INVALID_OBLOCK) {
        return DMC_ERR_INVALID;
    }
    if (smq->cache_pool[cblock].qkind != SMQ_Q_FREE) {
        return DMC_ERR_EXISTS;
    }
    if (ht_find(&smq->cache_ht, smq->cache_pool, oblock) != SMQ_NONE) {
        return DMC_ERR_EXISTS;
    }

    remove_from_cache_free_list(smq, cblock);

    lvl = (hint < DMC_SMQ_NR_CACHE_LEVELS) ? (dmc_u8)hint : (dmc_u8)(DMC_SMQ_NR_CACHE_LEVELS - 1U);
    smq->cache_pool[cblock].key = oblock;
    smq->cache_pool[cblock].hits = (dmc_u32)lvl + 1U;
    ht_insert(&smq->cache_ht, smq->cache_pool, cblock);
    if (dirty) {
        mq_push_tail(&smq->dirty_mq, smq->cache_pool, cblock, lvl, SMQ_Q_DIRTY);
    } else {
        mq_push_tail(&smq->clean_mq, smq->cache_pool, cblock, lvl, SMQ_Q_CLEAN);
    }
    return DMC_OK;
}

dmc_bool dmc_smq_lookup(const dmc_smq_t *smq,
                        dmc_oblock_t oblock,
                        dmc_cblock_t *out_cblock,
                        dmc_bool *out_dirty) {
    dmc_u32 idx;
    if (!smq) {
        return DMC_FALSE;
    }
    idx = ht_find(&smq->cache_ht, smq->cache_pool, oblock);
    if (idx == SMQ_NONE) {
        return DMC_FALSE;
    }
    if (out_cblock) {
        *out_cblock = idx;
    }
    if (out_dirty) {
        *out_dirty = (smq->cache_pool[idx].qkind == SMQ_Q_DIRTY) ? DMC_TRUE : DMC_FALSE;
    }
    return DMC_TRUE;
}

dmc_status_t dmc_smq_map(dmc_smq_t *smq,
                         dmc_oblock_t oblock,
                         dmc_bool is_write,
                         dmc_bool allow_promote,
                         dmc_bool mark_dirty_on_promote,
                         dmc_policy_result_t *out_res) {
    dmc_u32 idx;
    dmc_bool is_seq;
    dmc_u8 hotspot_lvl;
    dmc_u8 shadow_lvl;
    dmc_u8 cand_lvl;
    dmc_u8 victim_lvl = 0U;
    dmc_u32 victim_idx;
    dmc_oblock_t victim_oblock;
    dmc_bool victim_dirty;
    smq_mq_t *target_mq;
    smq_queue_kind_t target_qkind;

    (void)is_write;

    if (!smq || !out_res || oblock == DMC_INVALID_OBLOCK) {
        return DMC_ERR_INVALID;
    }

    dmc_pal_memset(out_res, 0, sizeof(*out_res));
    out_res->cblock = DMC_INVALID_CBLOCK;
    out_res->victim_oblock = DMC_INVALID_OBLOCK;

    smq_maybe_age(smq);

    /* 1. Fast path: resident cache hit */
    idx = ht_find(&smq->cache_ht, smq->cache_pool, oblock);
    if (idx != SMQ_NONE) {
        dmc_bool dirty = (smq->cache_pool[idx].qkind == SMQ_Q_DIRTY) ? DMC_TRUE : DMC_FALSE;
        smq_mq_t *mq = dirty ? &smq->dirty_mq : &smq->clean_mq;
        smq_queue_kind_t qk = dirty ? SMQ_Q_DIRTY : SMQ_Q_CLEAN;
        dmc_u8 lvl = smq->cache_pool[idx].level;

        mq_remove(mq, smq->cache_pool, idx);
        smq->cache_pool[idx].hits++;
        if (lvl + 1U < DMC_SMQ_NR_CACHE_LEVELS) {
            lvl++;
        }
        mq_push_tail(mq, smq->cache_pool, idx, lvl, qk);
        smq_touch_hotspot(smq, oblock);

        out_res->decision = DMC_DECISION_HIT;
        out_res->cblock = idx;
        out_res->is_dirty = dirty;
        return DMC_OK;
    }

    /* 2. Cache miss: evaluate sequentiality, hotspot, and shadow temperature */
    is_seq = smq_check_sequential(smq, oblock);
    hotspot_lvl = smq_touch_hotspot(smq, oblock);

    if (smq->policy == DMC_POLICY_CLEANER || !allow_promote || is_seq) {
        if (!is_seq) {
            smq_touch_shadow(smq, oblock, 0U);
        }
        out_res->decision = DMC_DECISION_MISS_BYPASS;
        return DMC_OK;
    }

    shadow_lvl = smq_touch_shadow(smq, oblock, 0U);
    cand_lvl = (dmc_u8)(shadow_lvl + (hotspot_lvl / 4U));
    if (cand_lvl >= DMC_SMQ_NR_CACHE_LEVELS) {
        cand_lvl = (dmc_u8)(DMC_SMQ_NR_CACHE_LEVELS - 1U);
    }

    target_mq = mark_dirty_on_promote ? &smq->dirty_mq : &smq->clean_mq;
    target_qkind = mark_dirty_on_promote ? SMQ_Q_DIRTY : SMQ_Q_CLEAN;

    /* 3. If free cache blocks exist, promote immediately */
    if (smq->cache_free_head != SMQ_NONE) {
        dmc_u32 cblock = free_pop(&smq->cache_free_head, smq->cache_pool);
        smq_remove_shadow(smq, oblock);

        smq->cache_pool[cblock].key = oblock;
        smq->cache_pool[cblock].hits = 1U;
        ht_insert(&smq->cache_ht, smq->cache_pool, cblock);
        mq_push_tail(target_mq, smq->cache_pool, cblock, cand_lvl, target_qkind);

        out_res->decision = DMC_DECISION_PROMOTE;
        out_res->cblock = cblock;
        out_res->is_dirty = mark_dirty_on_promote;
        return DMC_OK;
    }

    /*
     * 4. Cache is full: prefer evicting the coldest clean block if candidate
     *    outscores it by at least +1 level (anti-thrash hysteresis).
     *    If no clean blocks exist, allow evicting the coldest dirty block
     *    only if candidate outscores it by +2 levels.
     */
    victim_idx = mq_peek_lru(&smq->clean_mq, &victim_lvl);
    victim_dirty = DMC_FALSE;
    if (victim_idx != SMQ_NONE) {
        if (cand_lvl < (dmc_u8)(victim_lvl + 1U)) {
            out_res->decision = DMC_DECISION_MISS_BYPASS;
            return DMC_OK;
        }
        mq_remove(&smq->clean_mq, smq->cache_pool, victim_idx);
    } else {
        victim_idx = mq_peek_lru(&smq->dirty_mq, &victim_lvl);
        if (victim_idx == SMQ_NONE || cand_lvl < (dmc_u8)(victim_lvl + 2U)) {
            out_res->decision = DMC_DECISION_MISS_BYPASS;
            return DMC_OK;
        }
        victim_dirty = DMC_TRUE;
        mq_remove(&smq->dirty_mq, smq->cache_pool, victim_idx);
    }

    victim_oblock = smq->cache_pool[victim_idx].key;
    ht_remove(&smq->cache_ht, smq->cache_pool, victim_idx);

    /* Demote victim into shadow queue with decayed temperature */
    smq_touch_shadow(smq, victim_oblock, (dmc_u8)(victim_lvl / 2U));

    /* Promote candidate into the reclaimed cblock */
    smq_remove_shadow(smq, oblock);
    smq->cache_pool[victim_idx].key = oblock;
    smq->cache_pool[victim_idx].hits = 1U;
    ht_insert(&smq->cache_ht, smq->cache_pool, victim_idx);
    mq_push_tail(target_mq, smq->cache_pool, victim_idx, cand_lvl, target_qkind);

    out_res->decision = DMC_DECISION_REPLACE;
    out_res->cblock = victim_idx;
    out_res->is_dirty = mark_dirty_on_promote;
    out_res->victim_oblock = victim_oblock;
    out_res->victim_dirty = victim_dirty;
    return DMC_OK;
}

dmc_status_t dmc_smq_set_dirty(dmc_smq_t *smq,
                               dmc_cblock_t cblock,
                               dmc_bool dirty) {
    smq_entry_t *e;
    dmc_u8 lvl;

    if (!smq || cblock >= smq->cache_blocks) {
        return DMC_ERR_INVALID;
    }
    e = &smq->cache_pool[cblock];
    if (e->qkind != SMQ_Q_CLEAN && e->qkind != SMQ_Q_DIRTY) {
        return DMC_ERR_NOT_FOUND;
    }

    lvl = e->level;
    if (dirty && e->qkind == SMQ_Q_CLEAN) {
        mq_remove(&smq->clean_mq, smq->cache_pool, cblock);
        mq_push_tail(&smq->dirty_mq, smq->cache_pool, cblock, lvl, SMQ_Q_DIRTY);
    } else if (!dirty && e->qkind == SMQ_Q_DIRTY) {
        mq_remove(&smq->dirty_mq, smq->cache_pool, cblock);
        mq_push_tail(&smq->clean_mq, smq->cache_pool, cblock, lvl, SMQ_Q_CLEAN);
    }
    return DMC_OK;
}

dmc_status_t dmc_smq_remove_mapping(dmc_smq_t *smq,
                                    dmc_oblock_t oblock,
                                    dmc_cblock_t *out_freed_cblock) {
    dmc_u32 idx;
    if (!smq) {
        return DMC_ERR_INVALID;
    }
    idx = ht_find(&smq->cache_ht, smq->cache_pool, oblock);
    if (idx == SMQ_NONE) {
        return DMC_ERR_NOT_FOUND;
    }

    if (smq->cache_pool[idx].qkind == SMQ_Q_DIRTY) {
        mq_remove(&smq->dirty_mq, smq->cache_pool, idx);
    } else if (smq->cache_pool[idx].qkind == SMQ_Q_CLEAN) {
        mq_remove(&smq->clean_mq, smq->cache_pool, idx);
    }
    ht_remove(&smq->cache_ht, smq->cache_pool, idx);
    free_push(&smq->cache_free_head, smq->cache_pool, idx);

    if (out_freed_cblock) {
        *out_freed_cblock = idx;
    }
    return DMC_OK;
}

dmc_status_t dmc_smq_get_writeback_work(dmc_smq_t *smq,
                                        dmc_cblock_t *out_cblock,
                                        dmc_oblock_t *out_oblock) {
    dmc_u32 idx;
    if (!smq || !out_cblock || !out_oblock) {
        return DMC_ERR_INVALID;
    }
    idx = mq_peek_lru(&smq->dirty_mq, NULL);
    if (idx == SMQ_NONE) {
        return DMC_ERR_NOT_FOUND;
    }
    *out_cblock = idx;
    *out_oblock = smq->cache_pool[idx].key;
    return DMC_OK;
}

void dmc_smq_set_policy(dmc_smq_t *smq, dmc_policy_type_t policy) {
    if (smq) {
        smq->policy = policy;
    }
}

dmc_policy_type_t dmc_smq_get_policy(const dmc_smq_t *smq) {
    return smq ? smq->policy : DMC_POLICY_SMQ;
}

void dmc_smq_export_hints(const dmc_smq_t *smq, dmc_u32 *hints, dmc_u32 count) {
    dmc_u32 i;
    dmc_u32 n;
    if (!smq || !hints) {
        return;
    }
    n = (count < smq->cache_blocks) ? count : smq->cache_blocks;
    for (i = 0; i < n; ++i) {
        if (smq->cache_pool[i].qkind == SMQ_Q_CLEAN || smq->cache_pool[i].qkind == SMQ_Q_DIRTY) {
            hints[i] = (dmc_u32)smq->cache_pool[i].level;
        } else {
            hints[i] = 0U;
        }
    }
}

dmc_u32 dmc_smq_used_count(const dmc_smq_t *smq) {
    if (!smq) {
        return 0U;
    }
    return smq->clean_mq.count + smq->dirty_mq.count;
}

dmc_u32 dmc_smq_dirty_count(const dmc_smq_t *smq) {
    return smq ? smq->dirty_mq.count : 0U;
}
