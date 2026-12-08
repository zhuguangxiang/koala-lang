/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GC_H_
#define _KOALA_GC_H_

#include <pthread.h>
#include "vm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Stop-the-world, tri-color mark & sweep on a GC thread. */

/* Allocation buffer of one P: blocks and counters not merged into the heap
 * yet. Its lock is taken by the owner P (never contended but by gc_free of
 * a block of this buffer from another P); counters are read racily, with
 * atomic loads, to estimate the heap size.
 */
typedef struct _GCLocal {
    pthread_mutex_t lock;
    List list;
    int64_t used;
    int64_t nblocks;
    int64_t count;
    /* the P owning the buffer */
    int id;
} GCLocal;

static inline void gc_local_init(GCLocal *l, int id)
{
    pthread_mutex_init(&l->lock, NULL);
    init_list(&l->list);
    l->used = 0;
    l->nblocks = 0;
    l->count = 0;
    l->id = id;
}

/* max memory is KOALA_GC_MAX (e.g. 512M, 2G), 1G by default; exceeding it panics */
void gc_init(void);
void gc_fini(void);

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

/* free a normal block now, no _free callback; nothing may refer to it */
void gc_free(void *ptr);

/* called from roots and TypeObject._mark */
void gc_mark(void *ptr);

/* mark a TValue */
void gc_mark_value(TValue *val);

/* mark call frames, VM stack and shadow stack of a G */
void gc_mark_stack(KoalaState *ks);

/* Full collection by the GC thread: stops every mutator at its next safepoint,
 * the caller too, and returns the number of freed blocks
 */
size_t gc_collect(void);

/* allocations minus deallocations since the last collection, as python */
int64_t gc_get_count(void);

/* blocks on the normal list */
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
    double elapsed_ms;
} GCCycleStats;

/* accumulated over all collections, and the last one */
typedef struct _GCStats {
    size_t collections;
    size_t collected;
    size_t collected_size;
    GCCycleStats last;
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
