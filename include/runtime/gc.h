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
} MCache;

static inline void gc_mcache_init(MCache *mc, int id)
{
    (void)id;
    memset(mc, 0, sizeof(*mc));
}

/* max memory is KOALA_GC_MAX (e.g. 512M, 2G), 1G by default; exceeding it panics */
void gc_init(void);
void gc_fini(void);

/* The runtime is ready to collect: every scheduler mutator is started. Before
 * this is published, allocation is allowed but never triggers a collection
 * (the mutators are not all started, so a stop-the-world could never finish).
 */
void gc_ready(void);

/* Exit quiescence, a strict precondition (no drain): no pending request,
 * cycle, unconsumed result, barrier record or GC queue may exist, else it
 * panics; then the request door closes for good in this gc_init lifetime
 * (gc_collect and gc_ready panic afterwards). Call before tearing down any
 * runtime resource; normal and fast exit share it. Idempotent. */
void gc_quiesce(void);
int gc_quiesced(void);

/* Stop the GC thread and safepoints, keep the heap intact (fast exit:
 * the OS reclaims the memory when the process leaves) */
void gc_stop(void);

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

/* Write barrier (CMS v1): store first, then record the new reference while
 * concurrent marking is active; in GC_FULL these are plain stores. */

/* store one TValue slot */
void gc_wb_store(TValue *slot, TValue val);

/* copy n non-overlapping TValues from src to dst, then record dst's references */
void gc_wb_copy(TValue *dst, const TValue *src, size_t n);

/* move n TValues (overlap allowed), then record the destination references */
void gc_wb_move(TValue *dst, const TValue *src, size_t n);

/* store a raw GC block pointer (e.g. list->array); no TValue type check */
void gc_wb_store_ptr(void **slot, void *val);

/* Full collection by the GC thread: stops every mutator at its next safepoint,
 * the caller too, and returns the number of freed blocks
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
} GCCycleStats;

/* accumulated over all collections, and the last one */
typedef struct _GCStats {
    size_t collections;
    size_t collected;
    size_t collected_size;
    GCCycleStats last;
    /* CMS fallback cycles, by reason (pressure takes precedence). */
    size_t pressure_fallbacks;
    size_t buffer_fallbacks;
    /* CMS cycles that passed the mandatory VERIFY (0 in FULL mode) */
    size_t cms_cycles;
} GCStats;

void gc_get_stats(GCStats *stats);

/* block kinds */
#define GC_KIND_OBJECT 1 /* starts with OBJECT_HEAD, scanned by _mark */
#define GC_KIND_VALUES 2 /* TValue array, each value is marked */
#define GC_KIND_BYTES  3 /* byte array, no references */

/* observers, called by the collector; NULL members are skipped */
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
