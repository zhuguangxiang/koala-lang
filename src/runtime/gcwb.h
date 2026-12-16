/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GCWB_H_
#define _KOALA_GCWB_H_

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * P-local write barrier buffer (CMS v1, docs/koala_gc_cms_v1.md §2.3).
 * Private to the collector: gc.h exposes only the gc_wb_* store behavior,
 * never these internals. A buffer belongs to its owner P, not to a G; only
 * the owner appends. Full buffers are handed to the GC thread through a
 * locked filled queue, consumed, and recycled through a free pool. All
 * buffers are plain malloc memory, never gc_alloc: the barrier can run
 * inside the allocation path and must not recurse into the collector.
 */

/* pointers per buffer, fixed (docs §2.3) */
#define GC_WB_CAP 256

typedef struct _WBBuffer {
    /* filled-queue / free-pool link, guarded by WBQueue.lock */
    struct _WBBuffer *next;
    /* valid records; only the owner P writes while it owns the buffer */
    uint32_t count;
    void *entries[GC_WB_CAP];
} WBBuffer;

/* The filled queue and the free pool. The lock guards ONLY these lists and
 * the buffer ownership handoff; it must never nest with gc.lock, the
 * allocator locks, malloc/free, gc_collect, a safepoint poll or a callback
 * (docs §2.3, the v1 minimal lock model).
 */
typedef struct _WBQueue {
    pthread_mutex_t lock;
    WBBuffer *filled_head;
    WBBuffer *filled_tail;
    WBBuffer *free_list;
} WBQueue;

void gc_wb_queue_init(WBQueue *q);
/* free every buffer the queue still owns (filled + free pool); the P-local
 * buffers are freed separately by their owner */
void gc_wb_queue_fini(WBQueue *q);

/* malloc a zeroed buffer, NULL on failure; free one */
WBBuffer *gc_wb_alloc(void);
void gc_wb_free(WBBuffer *b);

/* Owner P: append one reference. Fast path is a local store, no lock and no
 * atomics. On overflow the slow path checks force_full, obtains a replacement
 * (free pool first, then malloc outside the lock), submits the full buffer
 * and switches. If no replacement can be obtained it sets force_full
 * (monotonic within a cycle) and keeps the full buffer and its records; it
 * never waits for the GC thread and never drops or overwrites a record.
 */
void gc_wb_push(WBQueue *q, WBBuffer **pbuf, void *ptr, _Atomic int *force_full);

/* Ownership handoffs, each a short critical section on WBQueue.lock */
void gc_wb_submit(WBQueue *q, WBBuffer *b);      /* owner P -> filled queue */
WBBuffer *gc_wb_take_filled(WBQueue *q);         /* GC: pop one, NULL if empty */
WBBuffer *gc_wb_take_free(WBQueue *q);           /* owner P: pop one, NULL if empty */
void gc_wb_return(WBQueue *q, WBBuffer *b);      /* GC: reset count, -> free pool */

/* STW only: the caller has consumed the owner P's partial records
 * (b->entries[0..count)); clear the count and KEEP the buffer with its P for
 * the next cycle (in-place reuse, no detach, no reinstall). No lock: the world
 * is stopped, the owner cannot be appending.
 */
void gc_wb_reset(WBBuffer *b);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_GCWB_H_ */