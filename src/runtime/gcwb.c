/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gcwb.h"
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

void gc_wb_queue_init(WBQueue *q)
{
    pthread_mutex_init(&q->lock, NULL);
    q->filled_head = NULL;
    q->filled_tail = NULL;
    q->free_list = NULL;
}

void gc_wb_queue_fini(WBQueue *q)
{
    /* the world is stopped and the GC thread has joined: no handoff races */
    WBBuffer *b = q->filled_head;
    while (b) {
        WBBuffer *n = b->next;
        free(b);
        b = n;
    }
    b = q->free_list;
    while (b) {
        WBBuffer *n = b->next;
        free(b);
        b = n;
    }
    q->filled_head = NULL;
    q->filled_tail = NULL;
    q->free_list = NULL;
    pthread_mutex_destroy(&q->lock);
}

#ifdef GC_WB_TEST_FAIL
/* test-only fault injection (test_gc_cycle): nonzero makes every later
 * gc_wb_alloc fail, driving the real exhaustion path in gc_wb_push */
_Atomic int gc_wb_test_fail_alloc;
/* test-only: called on the exhaustion branch right before force_full is
 * set, so a test can line up several P on their real set operation */
void (*gc_wb_test_fail_hook)(void);
#endif

WBBuffer *gc_wb_alloc(void)
{
#ifdef GC_WB_TEST_FAIL
    if (atomic_load_explicit(&gc_wb_test_fail_alloc, memory_order_relaxed)) return NULL;
#endif
    WBBuffer *b = malloc(sizeof(WBBuffer));
    if (b) {
        b->next = NULL;
        b->count = 0;
    }
    return b;
}

void gc_wb_free(WBBuffer *b) { free(b); }

void gc_wb_submit(WBQueue *q, WBBuffer *b)
{
    b->next = NULL;
    pthread_mutex_lock(&q->lock);
    if (q->filled_tail) {
        q->filled_tail->next = b;
    } else {
        q->filled_head = b;
    }
    q->filled_tail = b;
    pthread_mutex_unlock(&q->lock);
}

WBBuffer *gc_wb_take_filled(WBQueue *q)
{
    pthread_mutex_lock(&q->lock);
    WBBuffer *b = q->filled_head;
    if (b) {
        q->filled_head = b->next;
        if (!q->filled_head) q->filled_tail = NULL;
        b->next = NULL;
    }
    pthread_mutex_unlock(&q->lock);
    return b;
}

WBBuffer *gc_wb_take_free(WBQueue *q)
{
    pthread_mutex_lock(&q->lock);
    WBBuffer *b = q->free_list;
    if (b) {
        q->free_list = b->next;
        b->next = NULL;
    }
    pthread_mutex_unlock(&q->lock);
    return b;
}

void gc_wb_return(WBQueue *q, WBBuffer *b)
{
    b->count = 0;
    pthread_mutex_lock(&q->lock);
    b->next = q->free_list;
    q->free_list = b;
    pthread_mutex_unlock(&q->lock);
}

void gc_wb_reset(WBBuffer *b) { b->count = 0; }

void gc_wb_push(WBQueue *q, WBBuffer **pbuf, void *ptr, _Atomic int *force_full)
{
    WBBuffer *b = *pbuf;
    ASSERT(b); /* preallocated for every P at gc_ready */

    /* Fast path: owner-local append, no lock, no atomics. It deliberately
     * does NOT read force_full: a P whose buffer is not yet full may keep
     * appending after another P exhausted the pool (conservative
     * over-recording, harmless because the full STW fallback re-marks the
     * whole graph). Only a full buffer consults the flag below. */
    if (b->count < GC_WB_CAP) {
        b->entries[b->count++] = ptr;
        return;
    }

    /* Full: slow path. Once force_full is set this CMS cycle is being
     * abandoned; complete the store only, never append to the full buffer,
     * never overwrite a record, never retry or wait (docs §2.3). The flag is
     * monotonic within a cycle; the full STW fallback re-marks the whole
     * graph. Acquire/release per the docs §3.1 memory-order contract; a
     * relaxed optimization is deferred to the step 11 measurements.
     */
    if (atomic_load_explicit(force_full, memory_order_acquire)) return;

    /* Obtain the replacement BEFORE submitting the old buffer: free pool
     * first, then malloc outside the queue lock. */
    WBBuffer *nb = gc_wb_take_free(q);
    if (!nb) {
        nb = gc_wb_alloc();
        if (!nb) {
            /* keep the full buffer and its records (still owned by P) */
#ifdef GC_WB_TEST_FAIL
            if (gc_wb_test_fail_hook) gc_wb_test_fail_hook();
#endif
            atomic_store_explicit(force_full, 1, memory_order_release);
            return;
        }
    }

    gc_wb_submit(q, b); /* ownership transfers to the GC thread */
    *pbuf = nb;
    nb->entries[nb->count++] = ptr;
}

#ifdef __cplusplus
}
#endif
