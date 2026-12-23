/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GC_H_
#define _KOALA_GC_H_

#include <pthread.h>
#include <string.h>
#include "gcspan.h"
#include "vm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Stop-the-world, tri-color mark & sweep on a GC thread. */

/* Per-P span cache. Only the owner P writes these fields; the GC thread reads
 * them only while the world is stopped (the safepoint handshake makes the
 * writes visible). No lock, no atomics on the fast path.
 */
typedef struct _MCache {
    /* the span currently held for each size class, NULL if none */
    GCSpan *cur[GC_NUM_CLASSES];
    /* allocated bytes and blocks not settled into the heap yet */
    int64_t local_bytes;
    int64_t local_count;
    /*
     * gh-155: normal large blocks born on this P, linked without gc.lock.
     * Only the owner appends; gc_flush_mcaches splices them into large_list
     * at every STW point, before any heap walk (verify, reset, sweep).
     */
    List large_births;
} MCache;

static inline void gc_mcache_init(MCache *mc, int id)
{
    (void)id;
    memset(mc, 0, sizeof(*mc));
    init_list(&mc->large_births);
}

/* max memory is KOALA_GC_MAX (e.g. 512M, 2G), 1G by default; exceeding it panics.
 * The next trigger is live * (1 + KOALA_GC_PERCENT/100), percent 100 by default
 * (2x live, like GOGC), 0..10000
 */

/*
 * KOALA_GC_MODE selects the collector: stw (default, stop-the-world) or cms
 * (concurrent mark & sweep, opt-in).
 *
 * SATB barriers cover class fields, list elements/slices, dict (including
 * kwargs), hashset, collections (Stack/Queue/Deque), linkedlist and the static
 * native types that carry an explicit _mark (re.Pattern, zlib.Decompress,
 * binary.BinReader, the four socket address types), so cms workloads may
 * mutate those (gh-146 steps 6.1/6.2/6.3/6.4/6.5). hashset shares dict's
 * DictMap, so it inherits the same barriers.
 *
 * Every container write point is now wired, so step 6 has no remaining
 * container gap. Opening the full-type cms acceptance of design §11.2 is a
 * separate decision and stays closed until it is taken explicitly (§12
 * staging boundary). The default stw mode is unaffected throughout.
 */
void gc_init(void);

/* Open the GC trigger gate once every mutator is ready (after kl_m_start).
 * cms does not collect on trigger before this; stw is unaffected
 */
void gc_ready(void);

/*
 * Drain in-flight collection requests before the scheduler is torn down:
 * an async cms cycle started near exit still needs a stop-the-world
 * handshake, so the caller counts as stopped while it waits (gh-151).
 * Call before kl_m_stop, while idle workers are still counted as stopped
 */
void gc_quiesce(void);

/* Full teardown: stop the GC thread (gc_fini_fast), then free every object
 * (running _free hooks) and unmap the arenas
 */
void gc_fini(void);

/*
 * Fast-exit teardown: stop the GC thread and finish safepoints, leaving the heap to the OS
 * instead of walking every object.
 */
void gc_fini_fast(void);

/* normal object, starts with OBJECT_HEAD */
void *gc_alloc(int size);

/* perm object, never freed; a root one is traced by its _mark on every collection */
void *gc_alloc_perm(int size, int root);

/* TValue array of n elements, each value is marked */
TValue *gc_alloc_values(int n);

/* perm TValue array, never scanned or freed: its values must be perm too */
TValue *gc_alloc_perm_values(int n);

/* byte array, contains no references */
void *gc_alloc_bytes(int size);

/* perm byte array, never freed */
void *gc_alloc_perm_bytes(int size);

// Allocate a GC-managed object of the same size as the type pointed to by `ptr`
#define gc_alloc_obj(ptr) gc_alloc(sizeof(*(ptr)))

// Allocate a perm GC-managed object of the same size as the type pointed to by `ptr`
#define gc_alloc_perm_obj(ptr, root) gc_alloc_perm(sizeof(*(ptr)), (root))

/* called from roots and TypeObject._mark */
void gc_mark(void *ptr);

/* mark a TValue */
void gc_mark_value(TValue *val);

/* mark call frames, VM stack and shadow stack of a G */
void gc_mark_stack(KoalaState *ks);

/*---------------------------------------------------------------------------+
 |   CMS lazy stack scan (issue gh-146 step 3, design §5)                    |
 +---------------------------------------------------------------------------*/

/* if the collector is in the concurrent mark phase (GC_CO_MARK) */
int gc_is_co_mark(void);

/*
 * Switch-in channel: before the scheduler resumes a G during concurrent mark,
 * cover its stack if the snapshot has not (claim + shade the stack roots into
 * the owner P's barrier buffer, or wait for the GC thread's scan to finish).
 * A no-op outside GC_CO_MARK.
 */
void gc_stack_scan_switch_in(KoalaState *ks);

/*
 * Wait until the GC thread is done scanning this G's stack (gc_scanning == 0).
 * release_exec calls it before freeing the stack region so the GC never reads a
 * recycled stack. A no-op when no scan is in flight.
 */
void gc_stack_wait_scan(KoalaState *ks);

/*
 * Initialize a freshly spawned G's stack epoch: the running snapshot cycle
 * during concurrent mark (its empty stack is covered by the black TaskObject),
 * 0 otherwise.
 */
void gc_g_spawn_epoch(KoalaState *ks);

/*
 * Mark the stable TaskStruct fields (result/group): safe in every phase, they
 * are never freed by release_exec and immutable after finish. A finished G
 * leaves sched.all, so later cycles reach its ks only via the Task object's
 * gray scan and must mark result there (B1-R).
 */
void gc_g_mark_stable(KoalaState *ks);

/*
 * Mark the volatile TaskStruct metadata (fn/args/nargs). Called only with the
 * world stopped: STW-1 marks every live G, and stopped-phase gray scans
 * (stw FULL, cms Remark/FULL) call it from the G's _mark. During CO_MARK the
 * gray scan must skip it: release_exec frees args concurrently (B1).
 */
void gc_g_mark_meta(KoalaState *ks);

/*---------------------------------------------------------------------------+
 |   Write barrier (SATB deletion barrier, issue gh-146 step 2)               |
 +---------------------------------------------------------------------------*/

/*
 * Single-slot overwrite of a TValue inside scan unit `blk`.
 *
 * `blk` is the GC block responsible for scanning this slot (the scan unit,
 * A2/C3, §8.5), NOT the logical owner: list/stack/deque element slots pass
 * the VALUES array block (list->array), dict slots pass the entries block,
 * instance fields pass the instance object itself. Passing the logical host
 * would lose marks: when a ListObject is scanned black its array is only
 * grayed, not yet scanned, so old element values would escape shading.
 *
 * Black means fully scanned (acquire load pairs with the GC's release
 * blacken after scan, A1/§8.3), so the old refs are already covered and
 * need no shade. A NULL blk is treated as not black (conservative shade).
 *
 * During GC_CO_MARK: if blk is not black, shade the old value (record it,
 * never recolor), then publish the new value with the three-step seqlock
 * store (§8.1). Outside CO_MARK: plain store. Shade and store run in one
 * safepoint-free region (§3.1).
 */
void gc_wb_store(void *blk, TValue *slot, TValue val);

/*
 * Single-slot store without a scan unit, the counterpart of gc_wb_store: the
 * slot's old content is nil (finish's result, B1-R), so there is nothing to
 * shade and no `blk` to check. The value is snapshot-reachable or black-new.
 * Seqlock store during CO_MARK, plain store otherwise.
 */
void gc_wb_store_one(TValue *slot, TValue val);

/*
 * Storage-pointer replacement (list->array, dict entries, node next). During
 * CO_MARK: shade the old storage block unless the logical owner `owner` is
 * black, then release-publish the new pointer. Outside CO_MARK: plain store.
 */
void gc_wb_store_ptr(void *owner, void **slot, void *val);

/*
 * Explicit batch shade of the old values in [vals, vals+n) at a delete-only
 * site (no new value written). No-op outside CO_MARK or when blk is black.
 */
void gc_wb_shade(void *blk, TValue *vals, size_t n);

/* explicit shade of one underlying block (e.g. the old storage on a swap) */
void gc_wb_shade_ptr(void *ptr);

/* values-array single-slot overwrite: same semantics as gc_wb_store (§8.5) */
static inline void gc_wb_values_store(void *blk, TValue *slot, TValue val)
{
    gc_wb_store(blk, slot, val);
}

/*
 * Move n values src->dst inside scan unit blk. During CO_MARK, if blk is not
 * black, shade the destination range's old values first, then copy (§3.5).
 */
void gc_wb_values_move(void *blk, TValue *dst, const TValue *src, size_t n);

/* Full collection, returns the number of freed blocks. With one P the caller
 * is the only mutator (M is one per P) and collects on its own thread; this
 * mode does not support concurrent calls from threads without a P. Otherwise
 * the GC thread collects, stopping every mutator at its next safepoint, the
 * caller too
 */
size_t gc_collect(void);

/* normal blocks allocated since the last collection, perm/root excluded */
int64_t gc_get_count(void);

/* normal blocks in the heap: alive after the last collection plus new ones */
size_t gc_normal_count(void);

/* blocks on the perm list */
size_t gc_perm_count(void);

/* one collection; sizes include block headers */
typedef struct _GCCycleStats {
    size_t scanned;
    size_t freed;
    size_t freed_size;
    size_t alive;
    size_t alive_size;
    /* blocks with age over the threshold, not collected */
    size_t old;
    size_t old_size;
    double elapsed_ms;
    /* phases split out of elapsed_ms: mark roots, scan, sweep */
    double roots_ms;
    double scan_ms;
    double sweep_ms;
    /*
     * cms only (step 5.0): wall time of the two stop-the-world pauses, from
     * the stop handshake through the resume; 0 in stw mode, where the whole
     * elapsed_ms is one pause
     */
    double stw1_ms;
    double stw2_ms;
    /* cms fallback cause this cycle: 0 none, 1 pressure, 2 buffer exhaustion */
    int fallback;
} GCCycleStats;

/* accumulated over all collections, and the last one */
typedef struct _GCStats {
    size_t collections;
    size_t collected;
    size_t collected_size;
    /* sums of the per-cycle timings over all collections */
    double elapsed_ms;
    double roots_ms;
    double scan_ms;
    double sweep_ms;
    /* cms only: sums of the two pause times over all collections */
    double stw1_ms;
    double stw2_ms;
    /* cms only: full fallbacks by cause (§9.1), pressure vs buffer exhaustion */
    size_t pressure_fallbacks;
    size_t buffer_fallbacks;
    GCCycleStats last;
} GCStats;

void gc_get_stats(GCStats *stats);

/* block kinds */
#define GC_KIND_OBJECT 1 /* starts with OBJECT_HEAD, scanned by _mark */
#define GC_KIND_VALUES 2 /* TValue array, each value is marked */
#define GC_KIND_BYTES  3 /* byte array, no references */

/*
 * Sweep-time hook contract (G2, §7.1): TypeObject._free and on_free below run
 * while the collector frees a block — on the GC thread (concurrent sweep), on
 * a mutator taking a lagging span (sweep-on-take), or on the collecting thread
 * (stw / full fallback). They must not allocate GC memory (gc_alloc*) or call
 * gc_collect: an allocation re-enters the span slow path from inside the
 * sweep. Debug builds assert at the allocation entry; release builds keep the
 * inner mcache span and hand the outer one back to the central list (no leak).
 */

/* observers, called by the collector; NULL members are skipped. on_free runs
 * under the sweep-time hook contract above (GC thread, sweep-on-take mutator
 * or collecting thread); on_collect runs on the collecting thread (the caller
 * with one P, the GC thread otherwise)
 */
typedef struct _GCHooks {
    /* a block is about to be freed by a collection */
    void (*on_free)(void *ptr, int kind, size_t size);
    /* a collection is done */
    void (*on_collect)(const GCStats *stats);
} GCHooks;

/* NULL removes the hooks */
void gc_set_hooks(const GCHooks *hooks);

/* bytes held by gc blocks, headers included */
size_t gc_used(void);

/* KOALA_GC_MAX, 1G by default */
size_t gc_max(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_GC_H_ */
