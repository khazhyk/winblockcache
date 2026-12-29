/*
 * winblockcache - Stochastic Multi-Queue (SMQ) & Cleaner Policy
 *
 * Faithfully implements the core principles of Linux dm-cache's SMQ policy:
 *   - Separate 64-level Multi-Queues for Clean resident blocks, Dirty resident
 *     blocks, and Shadow (ghost/uncached) origin blocks.
 *   - Coarse-grained Hotspot Multi-Queue (16 levels, 16-block stride) to reward
 *     spatial locality and resist single-touch scan pollution.
 *   - Sequential stream detector to prevent large linear scans from thrashing
 *     the hot working set.
 *   - Periodic aging/demotion across queue levels so cooling blocks naturally
 *     sink toward eviction.
 *   - Cleaner policy mode that halts promotions and yields dirty blocks for
 *     ordered writeback.
 */

#ifndef DMC_SMQ_H
#define DMC_SMQ_H

#include "dmcache_pal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DMC_SMQ_NR_CACHE_LEVELS   64U
#define DMC_SMQ_NR_SHADOW_LEVELS  64U
#define DMC_SMQ_NR_HOTSPOT_LEVELS 16U
#define DMC_SMQ_HOTSPOT_SHIFT     4U  /* 16 contiguous origin blocks per hotspot */
#define DMC_SMQ_SEQ_STREAMS       8U  /* Number of tracked sequential streams */

typedef enum dmc_policy_decision {
    DMC_DECISION_HIT = 0,         /* Block is resident in cache at `cblock` */
    DMC_DECISION_MISS_BYPASS = 1, /* Miss; do not promote (serve from origin) */
    DMC_DECISION_PROMOTE = 2,     /* Miss; allocate free `cblock` for `oblock` */
    DMC_DECISION_REPLACE = 3      /* Miss; evict `victim_oblock` from `cblock` & promote `oblock` */
} dmc_policy_decision_t;

typedef struct dmc_policy_result {
    dmc_policy_decision_t decision;
    dmc_cblock_t cblock;        /* Target or resident cache block */
    dmc_bool     is_dirty;      /* For HIT: whether cached block is dirty */
    dmc_oblock_t victim_oblock; /* For REPLACE: evicted origin block */
    dmc_bool     victim_dirty;  /* For REPLACE: whether evicted block must be written back first */
} dmc_policy_result_t;

typedef struct dmc_smq dmc_smq_t;

/* Creates an SMQ policy instance sized for `cache_blocks` resident entries. */
dmc_smq_t *dmc_smq_create(dmc_u32 cache_blocks,
                          dmc_u32 sequential_threshold,
                          dmc_policy_type_t initial_policy);

void dmc_smq_destroy(dmc_smq_t *smq);

/* Restores a persisted mapping from on-disk metadata during mount/recovery. */
dmc_status_t dmc_smq_load_mapping(dmc_smq_t *smq,
                                  dmc_cblock_t cblock,
                                  dmc_oblock_t oblock,
                                  dmc_bool dirty,
                                  dmc_u32 hint);

/* Side-effect-free lookup (used by passthrough/discard/inspection paths). */
dmc_bool dmc_smq_lookup(const dmc_smq_t *smq,
                        dmc_oblock_t oblock,
                        dmc_cblock_t *out_cblock,
                        dmc_bool *out_dirty);

/*
 * Main policy lookup & migration decision hook.
 * Updates hit statistics, hotspot/shadow queues, sequential filter, and
 * aging clock. When returning PROMOTE or REPLACE, the mapping is immediately
 * registered in the policy's internal structures (call `dmc_smq_abort_promote`
 * if the underlying device I/O fails).
 */
dmc_status_t dmc_smq_map(dmc_smq_t *smq,
                         dmc_oblock_t oblock,
                         dmc_bool is_write,
                         dmc_bool allow_promote,
                         dmc_bool mark_dirty_on_promote,
                         dmc_policy_result_t *out_res);

/* Updates dirty status of a resident block (moves between clean & dirty MQs). */
dmc_status_t dmc_smq_set_dirty(dmc_smq_t *smq,
                               dmc_cblock_t cblock,
                               dmc_bool dirty);

/* Removes a mapping (used on discard/TRIM or passthrough invalidation). */
dmc_status_t dmc_smq_remove_mapping(dmc_smq_t *smq,
                                    dmc_oblock_t oblock,
                                    dmc_cblock_t *out_freed_cblock);

/*
 * Selects the coldest (lowest-level LRU) dirty block for background writeback
 * or cleaner drain. Returns DMC_ERR_NOT_FOUND if no dirty blocks remain.
 */
dmc_status_t dmc_smq_get_writeback_work(dmc_smq_t *smq,
                                        dmc_cblock_t *out_cblock,
                                        dmc_oblock_t *out_oblock);

/* Switches between DMC_POLICY_SMQ and DMC_POLICY_CLEANER at runtime. */
void dmc_smq_set_policy(dmc_smq_t *smq, dmc_policy_type_t policy);
dmc_policy_type_t dmc_smq_get_policy(const dmc_smq_t *smq);

/* Exports per-cblock queue level hints for on-disk metadata persistence. */
void dmc_smq_export_hints(const dmc_smq_t *smq, dmc_u32 *hints, dmc_u32 count);

/* Counters */
dmc_u32 dmc_smq_used_count(const dmc_smq_t *smq);
dmc_u32 dmc_smq_dirty_count(const dmc_smq_t *smq);

#ifdef __cplusplus
}
#endif

#endif /* DMC_SMQ_H */
