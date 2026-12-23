/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gcwb.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>

/*
 * Global write-barrier buffer exchange (design §3.4). The lock guards ONLY the
 * two queues' link manipulation; it must never be held across malloc/free,
 * gc_collect, a safepoint poll, gc.lock, an allocator lock, a _mark callback or
 * a wait on a mutator (no nesting). Buffer allocation happens outside the lock.
 */
typedef struct {
    pthread_mutex_t lock;
    /* full buffers waiting for the GC thread to consume */
    List filled;
    /* recycled empty buffers ready for reuse */
    List free_pool;

    /* number of buffers in the filled queue */
    int nr_filled;
    /* number of buffers in the free pool */
    int nr_free;

    /* fault injection: force pool+malloc to fail (testing only) */
    int fault;
    /* monotonic within a cycle, release/acquire */
    _Atomic int force_full;
    /* exhaustion raised force_full this cycle (fallback cause), rel/acq */
    _Atomic int buffer_fault;
} WBCacheExchange;

/* zero-initialized; gc_wb_init sets up the lock, queues and counters */
static WBCacheExchange gc_wb;

/* recover the WBCache from its queue link */
static inline WBCache *gc_wb_from_link(List *node)
{
    return (WBCache *)((char *)node - offsetof(WBCache, link));
}

void gc_wb_init(void)
{
    pthread_mutex_init(&gc_wb.lock, NULL);
    init_list(&gc_wb.filled);
    init_list(&gc_wb.free_pool);
    gc_wb.nr_filled = 0;
    gc_wb.nr_free = 0;
    gc_wb.fault = 0;
    atomic_store_explicit(&gc_wb.force_full, 0, memory_order_release);
    atomic_store_explicit(&gc_wb.buffer_fault, 0, memory_order_release);
}

/* detach every entry of queue into the private list out; called under lock */
static void gc_wb_drain(List *queue, List *out)
{
    if (list_empty(queue)) return;

    List *first = queue->next;
    List *last = queue->prev;
    first->prev = out;
    last->next = out;
    out->next = first;
    out->prev = last;
    init_list(queue);
}

/* free a detached chain of buffers; called outside the lock (no nesting) */
static void gc_wb_free_chain(List *chain)
{
    List *node = chain->next;
    while (node != chain) {
        List *nxt = node->next;
        free(gc_wb_from_link(node));
        node = nxt;
    }
}

void gc_wb_fini(void)
{
    List free_chain;
    List filled_chain;
    init_list(&free_chain);
    init_list(&filled_chain);

    /* splice both queues out under the lock, free them outside (§3.4) */
    pthread_mutex_lock(&gc_wb.lock);
    gc_wb_drain(&gc_wb.free_pool, &free_chain);
    gc_wb_drain(&gc_wb.filled, &filled_chain);
    gc_wb.nr_free = 0;
    gc_wb.nr_filled = 0;
    pthread_mutex_unlock(&gc_wb.lock);

    gc_wb_free_chain(&free_chain);
    gc_wb_free_chain(&filled_chain);
    pthread_mutex_destroy(&gc_wb.lock);
}

/* take a buffer from the free pool, NULL if empty; short lock, no malloc */
static WBCache *gc_wb_pool_take(void)
{
    pthread_mutex_lock(&gc_wb.lock);
    List *node = list_pop_front(&gc_wb.free_pool);
    if (node) gc_wb.nr_free--;
    pthread_mutex_unlock(&gc_wb.lock);

    if (!node) return NULL;
    return gc_wb_from_link(node);
}

/* malloc a fresh empty buffer; NULL on failure or fault injection (no lock) */
static WBCache *gc_wb_alloc(void)
{
    if (gc_wb.fault) return NULL;

    WBCache *wb = malloc(sizeof(WBCache));
    if (!wb) return NULL;
    wb->n = 0;
    return wb;
}

/* submit a full buffer to the filled queue; short lock, no malloc */
static void gc_wb_filled_push(WBCache *wb)
{
    pthread_mutex_lock(&gc_wb.lock);
    list_push_back(&gc_wb.filled, &wb->link);
    gc_wb.nr_filled++;
    pthread_mutex_unlock(&gc_wb.lock);
}

/*
 * Pool+malloc exhaustion: record the cause and request the full fallback
 * (step 5.0). buffer_fault rides with force_full: both reset together at
 * Remark/fallback teardown, so the STW-2 classification sees a consistent pair.
 */
static void gc_wb_exhaust(void)
{
    atomic_store_explicit(&gc_wb.buffer_fault, 1, memory_order_release);
    gc_wb_force_full();
}

void gc_wb_flush(WBCache **cur)
{
    WBCache *old = *cur;
    if (!old || old->n == 0) return;

    /* replacement first: pool (short lock) then malloc (no lock), §3.4 */
    WBCache *rep = gc_wb_pool_take();
    if (!rep) rep = gc_wb_alloc();
    if (!rep) {
        /* exhaustion: keep old buffer and records, fall back to full STW */
        gc_wb_exhaust();
        return;
    }

    gc_wb_filled_push(old);
    rep->n = 0;
    *cur = rep;
}

void gc_wb_push(WBCache **cur, void *obj)
{
    WBCache *wb = *cur;
    if (!wb) {
        /* first record: allocate the owner P's initial buffer */
        wb = gc_wb_pool_take();
        if (!wb) wb = gc_wb_alloc();
        if (!wb) {
            gc_wb_exhaust();
            return;
        }
        wb->n = 0;
        *cur = wb;
    }

    if (wb->n == GC_WB_CAPACITY) {
        gc_wb_flush(cur);
        wb = *cur;
        if (wb->n == GC_WB_CAPACITY) {
            /* still full: exhaustion, force_full set, do not overwrite */
            return;
        }
    }

    wb->objs[wb->n++] = obj;
}

WBCache *gc_wb_take_filled(void)
{
    pthread_mutex_lock(&gc_wb.lock);
    List *node = list_pop_front(&gc_wb.filled);
    if (node) gc_wb.nr_filled--;
    pthread_mutex_unlock(&gc_wb.lock);

    if (!node) return NULL;
    return gc_wb_from_link(node);
}

void gc_wb_return(WBCache *wb)
{
    if (!wb) return;

    wb->n = 0;
    pthread_mutex_lock(&gc_wb.lock);
    list_push_back(&gc_wb.free_pool, &wb->link);
    gc_wb.nr_free++;
    pthread_mutex_unlock(&gc_wb.lock);
}

void gc_wb_force_full(void) { atomic_store_explicit(&gc_wb.force_full, 1, memory_order_release); }

int gc_wb_force_full_get(void)
{
    return atomic_load_explicit(&gc_wb.force_full, memory_order_acquire);
}

void gc_wb_force_full_reset(void)
{
    atomic_store_explicit(&gc_wb.force_full, 0, memory_order_release);
    atomic_store_explicit(&gc_wb.buffer_fault, 0, memory_order_release);
}

int gc_wb_buffer_fault_get(void)
{
    return atomic_load_explicit(&gc_wb.buffer_fault, memory_order_acquire);
}

void gc_wb_set_fault(int on) { gc_wb.fault = on; }

int gc_wb_filled_count(void)
{
    pthread_mutex_lock(&gc_wb.lock);
    int n = gc_wb.nr_filled;
    pthread_mutex_unlock(&gc_wb.lock);
    return n;
}

int gc_wb_free_count(void)
{
    pthread_mutex_lock(&gc_wb.lock);
    int n = gc_wb.nr_free;
    pthread_mutex_unlock(&gc_wb.lock);
    return n;
}
