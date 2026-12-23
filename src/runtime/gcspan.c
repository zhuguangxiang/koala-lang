/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gcspan.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "common.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

/*---------------------------------------------------------------------------+
 |   Size classes                                                            |
 +---------------------------------------------------------------------------*/

/* payload classes: 16..128 by 16, 160..512 by 32, 640..21760 by 128 */
static uint16_t class_payload[GC_NUM_CLASSES];
/* index (size + 15) >> 4 of the first segment, index 8 is the last */
static uint8_t size_to_class[9];
static int classes_ready;

static void classes_init(void)
{
    if (classes_ready) return;
    int sc = 0;
    for (int p = 16; p <= 128; p += 16) class_payload[sc++] = (uint16_t)p;
    for (int p = 160; p <= 512; p += 32) class_payload[sc++] = (uint16_t)p;
    for (int p = 640; p <= 21760; p += 128) class_payload[sc++] = (uint16_t)p;
    ASSERT(sc == GC_NUM_CLASSES);
    size_to_class[0] = 0;
    for (int i = 1; i <= 8; i++) size_to_class[i] = (uint8_t)(i - 1);
    classes_ready = 1;
}

int gc_size_class(size_t size)
{
    classes_init();
    if (size <= 128) return size_to_class[(size + 15) >> 4];
    if (size <= 512) return 8 + (int)((size - 129) >> 5);
    if (size <= GC_SMALL_MAX) return 20 + (int)((size - 513) >> 7);
    return -1;
}

uint32_t gc_class_payload(int sc)
{
    classes_init();
    ASSERT(sc >= 0 && sc < GC_NUM_CLASSES);
    return class_payload[sc];
}

uint32_t gc_class_slot(int sc) { return gc_class_payload(sc) + GC_SLOT_HDR; }

/*---------------------------------------------------------------------------+
 |   Arena                                                                   |
 +---------------------------------------------------------------------------*/

_Static_assert(sizeof(GCArena) <= GC_SPAN_SIZE, "arena metas fit in one span");

/* map a 4MB arena, 4MB aligned; the first span keeps the metas */
static GCArena *arena_new(GCSpanHeap *h)
{
    void *raw =
        mmap(NULL, 2 * GC_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        log_fatal("gc: arena mmap failed.");
        abort();
    }
    uintptr_t base = ((uintptr_t)raw + GC_ARENA_SIZE - 1) & ~(GC_ARENA_SIZE - 1);
    /* trim both ends, or each arena would keep 4MB of address space extra */
    if (base != (uintptr_t)raw) munmap(raw, base - (uintptr_t)raw);
    uintptr_t end = (uintptr_t)raw + 2 * GC_ARENA_SIZE;
    if (base + GC_ARENA_SIZE != end)
        munmap((void *)(base + GC_ARENA_SIZE), end - base - GC_ARENA_SIZE);

    /* The arena is 4MB aligned, so it is already PMD-shaped: ask for transparent
     * huge pages to keep the fault count proportional to 2MB, not 4KB.
     */
    madvise((void *)base, GC_ARENA_SIZE, MADV_HUGEPAGE);

    GCArena *arena = (GCArena *)base;
    memset(arena, 0, sizeof(*arena));
    init_list(&arena->link);
    /* metas[0] is the meta span itself, never handed out */
    arena->metas[0].base = (char *)base;
    arena->metas[0].owner = -1;
    for (int i = 1; i < GC_SPANS_PER_ARENA; i++) {
        GCSpan *s = &arena->metas[i];
        init_list(&s->link);
        s->base = (char *)base + (uintptr_t)i * GC_SPAN_SIZE;
        s->owner = -1;
        list_push_back(&h->empty_ready, &s->link);
        h->nempty_ready++;
    }
    list_push_back(&h->arenas, &arena->link);
    h->narenas++;
    return arena;
}
/*---------------------------------------------------------------------------+
 |   Heap                                                                    |
 +---------------------------------------------------------------------------*/

void gc_span_heap_init(GCSpanHeap *h)
{
    classes_init();
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < GC_NUM_CLASSES; i++) {
        GCCentral *c = &h->central[i];
        pthread_mutex_init(&c->lock, NULL);
        init_list(&c->partial);
        init_list(&c->full);
    }
    pthread_mutex_init(&h->lock, NULL);
    init_list(&h->arenas);
    init_list(&h->empty_ready);
    init_list(&h->empty_released);
}

void gc_span_heap_fini(GCSpanHeap *h)
{
    GCArena *arena, *nxt;
    list_foreach_safe(arena, nxt, link, &h->arenas) {
        list_remove(&arena->link);
        munmap(arena, GC_ARENA_SIZE);
    }
    h->narenas = 0;
    h->nempty_ready = 0;
    h->nempty_released = 0;
    init_list(&h->empty_ready);
    init_list(&h->empty_released);
    for (int i = 0; i < GC_NUM_CLASSES; i++) {
        init_list(&h->central[i].partial);
        init_list(&h->central[i].full);
        pthread_mutex_destroy(&h->central[i].lock);
    }
    pthread_mutex_destroy(&h->lock);
}

/* an empty span: ready first, released next, a new arena as the last resort */
static GCSpan *empty_get(GCSpanHeap *h)
{
    pthread_mutex_lock(&h->lock);
    GCSpan *s = list_first(&h->empty_ready, GCSpan, link);
    if (s) {
        list_remove(&s->link);
        h->nempty_ready--;
    } else {
        s = list_first(&h->empty_released, GCSpan, link);
        if (s) {
            list_remove(&s->link);
            h->nempty_released--;
        } else {
            arena_new(h);
            s = list_first(&h->empty_ready, GCSpan, link);
            ASSERT(s);
            list_remove(&s->link);
            h->nempty_ready--;
        }
    }
    pthread_mutex_unlock(&h->lock);
    return s;
}

GCSpan *gc_span_get(GCSpanHeap *h, int sc, int owner, uint32_t epoch)
{
    ASSERT(sc >= 0 && sc < GC_NUM_CLASSES);
    ASSERT(owner >= 0);
    GCCentral *c = &h->central[sc];
    pthread_mutex_lock(&c->lock);
    /*
     * sweep-on-take (§7.1): detach the first partial span under the lock,
     * even a lagging one. The taker owns it exclusively from here on and
     * sweeps it before allocating (gc_refill); this file keeps no GC color
     * or hook knowledge (G1 layering).
     */
    GCSpan *s = list_first(&c->partial, GCSpan, link);
    if (s) {
        list_remove(&s->link);
        pthread_mutex_unlock(&c->lock);
        s->owner = (int16_t)owner;
        return s;
    }
    pthread_mutex_unlock(&c->lock);

    s = empty_get(h);
    s->slot_size = gc_class_slot(sc);
    s->nslots = (uint16_t)(GC_SPAN_SIZE / s->slot_size);
    s->nfree = s->nslots;
    s->bump = 0;
    s->sizeclass = (uint8_t)sc;
    s->freelist = NULL;
    s->owner = (int16_t)owner;
    /*
     * an empty span has nothing to sweep: stamp it with the caller's cycle
     * so the concurrent sweeper skips it (§7.2). The caller passes its own
     * gc.cycle; this file never reads the global heap.
     */
    s->sweep_epoch = epoch;
    return s;
}

void gc_span_put(GCSpanHeap *h, GCSpan *s)
{
    ASSERT(s->owner >= 0);
    s->owner = -1;
    if (s->nfree == s->nslots) {
        s->bump = 0;
        s->freelist = NULL;
        pthread_mutex_lock(&h->lock);
        list_push_back(&h->empty_ready, &s->link);
        h->nempty_ready++;
        pthread_mutex_unlock(&h->lock);
        return;
    }
    GCCentral *c = &h->central[s->sizeclass];
    pthread_mutex_lock(&c->lock);
    if (s->nfree > 0) {
        list_push_back(&c->partial, &s->link);
    } else {
        list_push_back(&c->full, &s->link);
    }
    pthread_mutex_unlock(&c->lock);
}
size_t gc_span_release_empty(GCSpanHeap *h, size_t keep)
{
    size_t n = 0;
    pthread_mutex_lock(&h->lock);
    while (h->nempty_ready * GC_SPAN_SIZE > keep) {
        GCSpan *s = list_first(&h->empty_ready, GCSpan, link);
        if (!s) break;
        list_remove(&s->link);
        h->nempty_ready--;
        madvise(s->base, GC_SPAN_SIZE, MADV_DONTNEED);
        list_push_back(&h->empty_released, &s->link);
        h->nempty_released++;
        n++;
    }
    pthread_mutex_unlock(&h->lock);
    return n;
}

/*---------------------------------------------------------------------------+
 |   Slots (only the owner P, or stopped-the-world)                          |
 +---------------------------------------------------------------------------*/

void *gc_span_alloc_slot(GCSpan *s)
{
    char *slot;
    if (s->freelist) {
        slot = (char *)s->freelist;
        s->freelist = *(void **)(slot + GC_SLOT_HDR);
    } else if (s->bump < s->nslots) {
        slot = s->base + (size_t)s->bump * s->slot_size;
        s->bump++;
    } else {
        return NULL;
    }
    memset(slot, 0, s->slot_size);
    s->nfree--;
    return slot;
}

void gc_span_free_slot(GCSpan *s, void *slot)
{
    ASSERT(s->nfree < s->nslots);
    *(void **)((char *)slot + GC_SLOT_HDR) = s->freelist;
    s->freelist = slot;
    s->nfree++;
}

#ifdef __cplusplus
}
#endif
