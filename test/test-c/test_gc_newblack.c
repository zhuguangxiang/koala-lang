/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Unit tests for the P-local new-black buffer module (gcnb.c, CMS v1 step
 * 9.2). The production module is compiled straight into this test; no gc.c,
 * no simulated GC phase and no test-only hook in the collector. A fake P is
 * just a NewBlackBuffer. malloc is wrapped at link time (-Wl,--wrap) to inject
 * chunk allocation failure without touching the production code.
 */

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include "gcnb.h"
#include "testhelp.h"

/* ---- link-time malloc wrapper: fault injection + allocation counter ---- */
void *__real_malloc(size_t n);
static int fail_malloc;
static size_t malloc_calls;
void *__wrap_malloc(size_t n)
{
    if (fail_malloc) return NULL;
    malloc_calls++;
    return __real_malloc(n);
}

#define PTR(v) ((void *)(uintptr_t)(v))

static _Atomic int force_full;
static void reset_flag(void) { atomic_store_explicit(&force_full, 0, memory_order_relaxed); }
static int flag(void) { return atomic_load_explicit(&force_full, memory_order_acquire); }

/* count chunks in a detached list */
static int chunk_count(NBChunk *c)
{
    int n = 0;
    for (; c; c = c->next) n++;
    return n;
}

/* init / empty */
static void test_init(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    test_cond("init: empty list", nb.head == NULL && nb.tail == NULL);
    test_cond("init: zero count", gc_nb_count(&nb) == 0);
    test_cond("init: take returns NULL", gc_nb_take(&nb) == NULL);
    gc_nb_fini(&nb);
    test_cond("init: fini of empty is safe", nb.head == NULL && nb.tail == NULL);
}

/* single chunk, below capacity */
static void test_single_chunk(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    for (int i = 0; i < 100; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    test_cond("single: one chunk", chunk_count(nb.head) == 1);
    test_cond("single: count 100", gc_nb_count(&nb) == 100 && nb.head->count == 100);
    test_cond("single: records in order",
              nb.head->entries[0] == PTR(1) && nb.head->entries[99] == PTR(100));
    test_cond("single: tail is head", nb.tail == nb.head);
    test_cond("single: no exhaustion", flag() == 0);
    gc_nb_fini(&nb);
}

/* 255 / 256 / 257: the chunk growth boundary */
static void test_boundaries(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    for (int i = 0; i < 255; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    test_cond("255: still one chunk", chunk_count(nb.head) == 1 && nb.head->count == 255);

    gc_nb_push(&nb, PTR(256), &force_full); /* fills to 256, no growth yet */
    test_cond("256th fills the chunk", nb.head->count == 256 && chunk_count(nb.head) == 1);
    test_cond("256th: tail still head", nb.tail == nb.head);

    gc_nb_push(&nb, PTR(257), &force_full); /* overflow: grow a second chunk */
    test_cond("257th: second chunk holds one",
              chunk_count(nb.head) == 2 && nb.tail->count == 1 && nb.tail->entries[0] == PTR(257));
    test_cond("257th: first chunk intact",
              nb.head->count == 256 && nb.head->entries[0] == PTR(1) &&
              nb.head->entries[255] == PTR(256));
    test_cond("257th: total 257", gc_nb_count(&nb) == 257);
    test_cond("boundaries: no exhaustion", flag() == 0);
    gc_nb_fini(&nb);
}

/* several full chunks plus a partial tail, order preserved across the list */
static void test_multi_chunk(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    int total = GC_NB_CAP * 3 + 5;
    for (int i = 0; i < total; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    test_cond("multi: four chunks", chunk_count(nb.head) == 4);
    test_cond("multi: total count", gc_nb_count(&nb) == (size_t)total);

    /* take detaches the whole list and resets the buffer */
    NBChunk *c = gc_nb_take(&nb);
    test_cond("multi: take resets buffer",
              nb.head == NULL && nb.tail == NULL && gc_nb_count(&nb) == 0);
    int seen = 0, ok = 1;
    for (NBChunk *it = c; it; it = it->next) {
        for (uint32_t i = 0; i < it->count; i++) {
            if (it->entries[i] != PTR(seen + 1)) ok = 0;
            seen++;
        }
    }
    test_cond("multi: records in order across chunks", ok && seen == total);
    gc_nb_free_chunks(c);

    /* the buffer is reusable after a take */
    gc_nb_push(&nb, PTR(999), &force_full);
    test_cond("multi: reusable after take", gc_nb_count(&nb) == 1 && nb.head->entries[0] == PTR(999));
    gc_nb_fini(&nb);
}

/* two P-local buffers stay independent */
static void test_multi_p(void)
{
    NewBlackBuffer p0, p1;
    gc_nb_init(&p0);
    gc_nb_init(&p1);
    reset_flag();
    for (int i = 0; i < GC_NB_CAP + 10; i++) gc_nb_push(&p0, PTR(i + 1), &force_full);
    for (int i = 0; i < 5; i++) gc_nb_push(&p1, PTR(1000 + i), &force_full);
    test_cond("multi-p: p0 two chunks", chunk_count(p0.head) == 2 && gc_nb_count(&p0) == GC_NB_CAP + 10);
    test_cond("multi-p: p1 one chunk", chunk_count(p1.head) == 1 && gc_nb_count(&p1) == 5);

    NBChunk *c0 = gc_nb_take(&p0);
    test_cond("multi-p: taking p0 leaves p1", gc_nb_count(&p0) == 0 && gc_nb_count(&p1) == 5);
    test_cond("multi-p: p1 records intact", p1.head->entries[0] == PTR(1000) && p1.head->entries[4] == PTR(1004));
    gc_nb_free_chunks(c0);
    gc_nb_fini(&p0);
    gc_nb_fini(&p1);
}

/* first-chunk malloc failure: force_full set, nothing registered */
static void test_fail_first(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    fail_malloc = 1;
    gc_nb_push(&nb, PTR(1), &force_full);
    fail_malloc = 0;
    test_cond("fail-first: force_full set", flag() == 1);
    test_cond("fail-first: nothing registered", nb.head == NULL && gc_nb_count(&nb) == 0);
    gc_nb_fini(&nb);
}

/* grow failure: force_full set, already-registered chunk preserved */
static void test_fail_grow(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    for (int i = 0; i < GC_NB_CAP; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    test_cond("fail-grow: first chunk full", nb.head->count == GC_NB_CAP && flag() == 0);

    fail_malloc = 1;
    gc_nb_push(&nb, PTR(GC_NB_CAP + 1), &force_full); /* cannot grow */
    fail_malloc = 0;
    test_cond("fail-grow: force_full set", flag() == 1);
    test_cond("fail-grow: first chunk preserved",
              chunk_count(nb.head) == 1 && nb.head->count == GC_NB_CAP && nb.tail == nb.head);
    test_cond("fail-grow: dropped record not stored", gc_nb_count(&nb) == GC_NB_CAP);
    gc_nb_fini(&nb);
}

/* once force_full is set, further pushes are no-ops and allocate nothing */
static void test_force_full_drops(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();
    gc_nb_push(&nb, PTR(1), &force_full);
    atomic_store_explicit(&force_full, 1, memory_order_release);
    size_t before = malloc_calls;
    for (int i = 0; i < GC_NB_CAP * 2; i++) gc_nb_push(&nb, PTR(i + 2), &force_full);
    test_cond("drops: count unchanged", gc_nb_count(&nb) == 1);
    test_cond("drops: no allocation while abandoned", malloc_calls == before);
    test_cond("drops: force_full stays set", flag() == 1);
    gc_nb_fini(&nb);
}

/* heap-allocated buffer struct: new/delete lifecycle + struct alloc failure */
static void test_new_delete(void)
{
    reset_flag();
    NewBlackBuffer *nb = gc_nb_new();
    test_cond("new: non-null", nb != NULL);
    if (!nb) return;
    test_cond("new: empty struct", nb->head == NULL && nb->tail == NULL);
    for (int i = 0; i < GC_NB_CAP + 1; i++) gc_nb_push(nb, PTR(i + 1), &force_full);
    test_cond("new: grows chunks", gc_nb_count(nb) == GC_NB_CAP + 1);
    gc_nb_delete(nb); /* frees chunks + struct; ASAN checks for leaks */
    gc_nb_delete(NULL); /* NULL is a safe no-op (ASAN would flag a bad free) */

    /* the struct itself is malloc'd: inject failure and expect NULL */
    fail_malloc = 1;
    NewBlackBuffer *bad = gc_nb_new();
    fail_malloc = 0;
    test_cond("new: alloc failure returns NULL", bad == NULL);
    gc_nb_delete(bad); /* NULL delete stays safe */
}

/* force_full is cycle-global: P0 exhausting it stops P1 too, even though P1
 * still has spare capacity; both P's already-registered records stay intact */
static void test_cross_p_failure(void)
{
    NewBlackBuffer p0, p1;
    gc_nb_init(&p0);
    gc_nb_init(&p1);
    reset_flag();
    for (int i = 0; i < GC_NB_CAP; i++) gc_nb_push(&p0, PTR(i + 1), &force_full);
    gc_nb_push(&p1, PTR(9000), &force_full); /* P1 has 255 free slots */
    test_cond("cross-p: no exhaustion yet", flag() == 0);

    fail_malloc = 1;
    gc_nb_push(&p0, PTR(GC_NB_CAP + 1), &force_full); /* P0 cannot grow */
    fail_malloc = 0;
    test_cond("cross-p: p0 sets force_full", flag() == 1);

    size_t before = malloc_calls;
    gc_nb_push(&p1, PTR(9001), &force_full); /* P1 sees the shared flag */
    test_cond("cross-p: p1 drops despite spare capacity", gc_nb_count(&p1) == 1);
    test_cond("cross-p: p1 allocates nothing", malloc_calls == before);
    test_cond("cross-p: p0 records preserved", gc_nb_count(&p0) == GC_NB_CAP);
    test_cond("cross-p: p0 record contents intact",
              p0.head->entries[0] == PTR(1) && p0.head->entries[GC_NB_CAP - 1] == PTR(GC_NB_CAP));
    test_cond("cross-p: p1 record preserved", p1.head->entries[0] == PTR(9000));
    gc_nb_fini(&p0);
    gc_nb_fini(&p1);
}

/* the buffer is reused across cycles: register -> take -> free -> fault ->
 * abandon -> reset -> register again, with no stale state between cycles */
static void test_multi_cycle(void)
{
    NewBlackBuffer nb;
    gc_nb_init(&nb);
    reset_flag();

    /* cycle 1: normal registration, collector takes the list at STW-2 */
    for (int i = 0; i < GC_NB_CAP + 5; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    NBChunk *taken = gc_nb_take(&nb);
    test_cond("cycle1: taken two chunks", chunk_count(taken) == 2);
    test_cond("cycle1: buffer emptied", nb.head == NULL && nb.tail == NULL && gc_nb_count(&nb) == 0);
    gc_nb_free_chunks(taken);
    reset_flag(); /* simulate the next cycle clearing force_full */

    /* cycle 2: grow fails, the cycle is abandoned and the list discarded */
    for (int i = 0; i < GC_NB_CAP; i++) gc_nb_push(&nb, PTR(i + 1), &force_full);
    fail_malloc = 1;
    gc_nb_push(&nb, PTR(GC_NB_CAP + 1), &force_full);
    fail_malloc = 0;
    test_cond("cycle2: abandoned", flag() == 1);
    gc_nb_fini(&nb); /* fallback discards the registered chunks */
    test_cond("cycle2: discarded empty", nb.head == NULL && nb.tail == NULL && gc_nb_count(&nb) == 0);
    reset_flag();

    /* cycle 3: healthy again, registration resumes from a clean buffer */
    gc_nb_push(&nb, PTR(42), &force_full);
    test_cond("cycle3: registers again", gc_nb_count(&nb) == 1 && nb.head->entries[0] == PTR(42));
    test_cond("cycle3: no exhaustion", flag() == 0);
    gc_nb_fini(&nb);
}

int main(void)
{
    test_init();
    test_single_chunk();
    test_boundaries();
    test_multi_chunk();
    test_multi_p();
    test_fail_first();
    test_fail_grow();
    test_force_full_drops();
    test_new_delete();
    test_cross_p_failure();
    test_multi_cycle();
    test_report();
    return 0;
}