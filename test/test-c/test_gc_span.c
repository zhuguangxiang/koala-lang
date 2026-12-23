/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <string.h>
#include "gcspan.h"
#include "testhelp.h"

static GCSpanHeap heap;

static void test_classes(void)
{
    test_cond("class: 0 and 16 map to class 0",
              gc_size_class(0) == 0 && gc_size_class(16) == 0);
    test_cond("class: 17 maps to class 1", gc_size_class(17) == 1);
    test_cond("class: 128 -> 7, 129 -> 8",
              gc_size_class(128) == 7 && gc_size_class(129) == 8);
    test_cond("class: 512 -> 19, 513 -> 20",
              gc_size_class(512) == 19 && gc_size_class(513) == 20);
    test_cond("class: 2048 -> 31, 2049 -> 32 (gh-155 extended range)",
              gc_size_class(2048) == 31 && gc_size_class(2049) == 32);
    test_cond("class: 21760 -> 185, 21761 -> -1",
              gc_size_class(21760) == 185 && gc_size_class(21761) == -1);
    test_cond("class: last payload is GC_SMALL_MAX",
              gc_class_payload(GC_NUM_CLASSES - 1) == GC_SMALL_MAX);

    /* every size maps to a class that fits, and payloads are monotonic */
    int ok = 1;
    for (size_t sz = 0; sz <= GC_SMALL_MAX; sz++) {
        int sc = gc_size_class(sz);
        if (sc < 0 || sc >= GC_NUM_CLASSES) ok = 0;
        if (gc_class_payload(sc) < sz) ok = 0;
        if (gc_class_slot(sc) != gc_class_payload(sc) + GC_SLOT_HDR) ok = 0;
        if (gc_size_class(gc_class_payload(sc)) != sc) ok = 0;
        if (sc > 0 && gc_class_payload(sc) <= gc_class_payload(sc - 1)) ok = 0;
        if (sc < GC_NUM_CLASSES - 1) {
            if (gc_size_class(gc_class_payload(sc) + 1) != sc + 1) ok = 0;
        }
    }
    test_cond("class: mapping is exact and monotonic for 0..GC_SMALL_MAX", ok);
}

static void test_align(void)
{
    int ok = 1;
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCSpan *s = gc_span_get(&heap, sc, 0, 0);
        if ((uintptr_t)s->base & (GC_SPAN_SIZE - 1)) ok = 0;
        if (s->nslots != GC_SPAN_SIZE / gc_class_slot(sc)) ok = 0;
        for (int i = 0; i < s->nslots; i++) {
            char *slot = s->base + (size_t)i * s->slot_size;
            if ((uintptr_t)slot & 15) ok = 0;
            if ((uintptr_t)(slot + GC_SLOT_HDR) & 15) ok = 0;
            if (gc_span_of(slot) != s) ok = 0;
            if (gc_span_of(slot + GC_SLOT_HDR) != s) ok = 0;
        }
        if (gc_span_of(s->base + GC_SPAN_SIZE - 1) != s) ok = 0;
        gc_span_put(&heap, s);
    }
    test_cond("align: header and payload 16B aligned in every class", ok);
}

static void test_slots(void)
{
    GCSpan *s = gc_span_get(&heap, 0, 0, 0);
    int n = s->nslots;
    void **slots = calloc((size_t)n, sizeof(void *));
    int ok = 1;
    for (int i = 0; i < n; i++) {
        slots[i] = gc_span_alloc_slot(s);
        if (!slots[i]) ok = 0;
    }
    test_cond("slot: bump hands out every slot", ok && s->nfree == 0);
    test_cond("slot: full span returns NULL", gc_span_alloc_slot(s) == NULL);

    /* LIFO reuse and zeroing */
    memset(slots[0], 0xAB, s->slot_size);
    memset(slots[1], 0xAB, s->slot_size);
    gc_span_free_slot(s, slots[0]);
    gc_span_free_slot(s, slots[1]);
    test_cond("slot: nfree counts freed slots", s->nfree == 2);
    void *a = gc_span_alloc_slot(s);
    void *b = gc_span_alloc_slot(s);
    test_cond("slot: freelist reuses LIFO", a == slots[1] && b == slots[0]);
    char zero[GC_SLOT_HDR + 16];
    memset(zero, 0, sizeof(zero));
    test_cond("slot: reused slot is zeroed", memcmp(b, zero, s->slot_size) == 0);
    gc_span_put(&heap, s);
    free(slots);
}

static void test_put_get(void)
{
    /* a full span goes to the full list and is not touched again */
    GCSpan *s = gc_span_get(&heap, 1, 0, 0);
    while (gc_span_alloc_slot(s)) {}
    gc_span_put(&heap, s);
    test_cond("put: full span goes to full, owner -1",
              s->owner == -1 && list_first(&heap.central[1].full, GCSpan, link) == s);

    /* another span: two slots taken, one freed -> partial */
    GCSpan *p = gc_span_get(&heap, 1, 0, 0);
    void *a = gc_span_alloc_slot(p);
    void *b = gc_span_alloc_slot(p);
    gc_span_free_slot(p, a);
    gc_span_put(&heap, p);
    test_cond("put: span with a free slot goes to partial",
              list_first(&heap.central[1].partial, GCSpan, link) == p);
    GCSpan *t = gc_span_get(&heap, 1, 3, 0);
    test_cond("get: partial is reused first, owner set", t == p && t->owner == 3);

    /* free the last taken slot: never bumped slots count as free too */
    gc_span_free_slot(t, b);
    size_t nready = heap.nempty_ready;
    gc_span_put(&heap, t);
    test_cond("put: empty span goes to empty_ready, bump reset",
              heap.nempty_ready == nready + 1 && t->bump == 0 && !t->freelist);
}
static void test_release(void)
{
    /* a private heap: one dirtied span, then all empty spans released */
    GCSpanHeap h;
    gc_span_heap_init(&h);
    GCSpan *s = gc_span_get(&h, 2, 0, 0);
    void *slot = gc_span_alloc_slot(s);
    memset(slot, 0xCD, s->slot_size);
    gc_span_free_slot(s, slot);
    gc_span_put(&h, s);
    size_t nready = h.nempty_ready;
    size_t n = gc_span_release_empty(&h, 0);
    test_cond("release: all ready spans madvised and moved to released",
              n == nready && h.nempty_ready == 0 && h.nempty_released == nready);

    /* the dirtied span reads as zero now, before any allocation */
    char zero[GC_SLOT_HDR + 48];
    memset(zero, 0, sizeof(zero));
    test_cond("release: madvised span reads as zero",
              memcmp(s->base, zero, s->slot_size) == 0);

    /* released spans are reused before a new arena is mapped */
    GCSpan *t = gc_span_get(&h, 2, 0, 0);
    test_cond("release: released span is reused, no new arena",
              t && h.nempty_released == nready - 1 && h.narenas == 1);
    gc_span_put(&h, t);

    /* a release with enough keep must not touch released spans again */
    size_t released = h.nempty_released;
    n = gc_span_release_empty(&h, (h.nempty_ready + 1) * GC_SPAN_SIZE);
    test_cond("release: nothing to do is a no-op",
              n == 0 && h.nempty_released == released);
    gc_span_heap_fini(&h);
}

static void test_arena_grow(void)
{
    GCSpanHeap h;
    gc_span_heap_init(&h);
    GCSpan *spans[GC_SPANS_PER_ARENA];
    int ok = 1;
    for (int i = 0; i < GC_SPANS_PER_ARENA - 1; i++) {
        spans[i] = gc_span_get(&h, 0, 0, 0);
        if (!spans[i]) ok = 0;
    }
    test_cond("arena: 63 spans from one arena",
              ok && h.narenas == 1 && h.nempty_ready == 0);
    /* the arena itself is 4MB aligned; the first object span follows the meta span */
    uintptr_t ab = (uintptr_t)spans[0]->base & ~(GC_ARENA_SIZE - 1);
    test_cond("arena: 4MB aligned, meta span first",
              (uintptr_t)spans[0]->base - GC_SPAN_SIZE == ab);
    GCSpan *s = gc_span_get(&h, 0, 0, 0);
    test_cond("arena: the 64th span grows a new arena",
              s && h.narenas == 2 && h.nempty_ready == GC_SPANS_PER_ARENA - 2);
    gc_span_heap_fini(&h);
    test_cond("arena: fini resets the heap",
              h.narenas == 0 && h.nempty_ready == 0 && h.nempty_released == 0);
}

static void test_epoch_stamp(void)
{
    GCSpanHeap h;
    gc_span_heap_init(&h);
    /* an empty span taken is stamped with the caller's cycle */
    GCSpan *s = gc_span_get(&h, 1, 0, 7);
    test_cond("epoch: empty span stamped at take", s->sweep_epoch == 7);
    void *a = gc_span_alloc_slot(s);
    (void)a;
    gc_span_put(&h, s);

    /*
     * sweep-on-take (§7.1): a lagging partial is handed to the taker as-is
     * (detached, owner set, stamp untouched); the caller sweeps it before
     * use — gcspan.c itself never sweeps or re-stamps a partial span
     */
    GCSpan *t = gc_span_get(&h, 1, 3, 9);
    test_cond("epoch: lagging partial taken for sweep-on-take", t == s && t->owner == 3);
    test_cond("epoch: taker keeps the lagging stamp (caller sweeps)", t->sweep_epoch == 7);
    gc_span_put(&h, t);

    /* a same-epoch partial is reused and keeps its stamp */
    GCSpan *u = gc_span_get(&h, 1, 0, 7);
    test_cond("epoch: same-epoch partial reused", u == s && u->sweep_epoch == 7);
    gc_span_put(&h, u);
    gc_span_heap_fini(&h);
}

int main(void)
{
    gc_span_heap_init(&heap);
    test_classes();
    test_align();
    test_slots();
    test_put_get();
    test_release();
    test_arena_grow();
    test_epoch_stamp();
    gc_span_heap_fini(&heap);
    test_report();
    return 0;
}