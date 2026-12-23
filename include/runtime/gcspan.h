/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GCSPAN_H_
#define _KOALA_GCSPAN_H_

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include "list.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Span allocator of small GC blocks (see docs/koala_gc_alloc.md).
 *
 * An arena is 4MB, 4MB aligned; its first span keeps the span metas, the
 * other 63 spans hold slots. A span holds slots of one size class; a slot
 * is a 16B header followed by the payload, both 16 bytes aligned.
 */

#define GC_SPAN_SHIFT      16
#define GC_SPAN_SIZE       ((uintptr_t)1 << GC_SPAN_SHIFT)
#define GC_ARENA_SIZE      ((uintptr_t)4 << 20)
#define GC_SPANS_PER_ARENA ((int)(GC_ARENA_SIZE / GC_SPAN_SIZE))
/*
 * gh-155: GC_SMALL_MAX raised from 2048 so high-churn string/bytes workloads
 * stay on the lock-free span path instead of the per-block malloc large path.
 * 21760 is the largest 128-aligned class keeping >=3 slots per 64KB span
 * (worst tail waste ~25%), and keeps the class count (186) within
 * GCSpan.sizeclass's uint8_t. Span slots are zeroed by gc_span_alloc_slot, so
 * the nil semantics the large (calloc) path provided hold across the new range.
 */
#define GC_NUM_CLASSES     186
#define GC_SMALL_MAX       21760
#define GC_SLOT_HDR        16

/* size class of a payload of `size` bytes, -1 if larger than GC_SMALL_MAX */
int gc_size_class(size_t size);
/* the largest payload of the class `sc` */
uint32_t gc_class_payload(int sc);
/* the slot size (header + payload) of the class `sc` */
uint32_t gc_class_slot(int sc);

typedef struct _GCSpan {
    /* in a central partial/full list, or in empty_ready/empty_released */
    List link;
    /* the first slot */
    char *base;
    uint32_t slot_size;
    uint16_t nslots;
    /* exact only while owned by a P or stopped-the-world */
    uint16_t nfree;
    /* index of the next never used slot */
    uint16_t bump;
    uint8_t sizeclass;
    /* the P owning the span, -1 in a central or an empty list,
     * -2 while the GC sweeper holds it detached (§7.1)
     */
    int16_t owner;
    /* free slots (header address), the next one at slot + GC_SLOT_HDR */
    void *freelist;
    /*
     * Collection cycle in which this span was last swept. The concurrent
     * sweeper and sweep-on-take skip a span whose sweep_epoch equals the
     * current gc.cycle (already swept this cycle); a lagging stamp means the
     * span still holds garbage to reclaim (design §7.2). Re-stamped every
     * cycle, so a 32-bit equality comparison is wrap-safe.
     */
    uint32_t sweep_epoch;
} GCSpan;

typedef struct _GCArena {
    List link;
    /* metas[0] is the meta span itself, never used */
    GCSpan metas[GC_SPANS_PER_ARENA];
} GCArena;

typedef struct _GCCentral {
    pthread_mutex_t lock;
    /* spans with free slots */
    List partial;
    List full;
} GCCentral;

/* lock order: a central lock before the heap lock, never the reverse */
typedef struct _GCSpanHeap {
    GCCentral central[GC_NUM_CLASSES];
    pthread_mutex_t lock;
    List arenas;
    size_t narenas;
    /* empty spans, memory still mapped */
    List empty_ready;
    size_t nempty_ready;
    /* empty spans given back to the OS by madvise */
    List empty_released;
    size_t nempty_released;
} GCSpanHeap;

void gc_span_heap_init(GCSpanHeap *h);
/* unmap all arenas: at exit only */
void gc_span_heap_fini(GCSpanHeap *h);

/* the span of a slot or a payload, which must be a small block */
static inline GCSpan *gc_span_of(void *addr)
{
    uintptr_t a = (uintptr_t)addr;
    GCArena *arena = (GCArena *)(a & ~(GC_ARENA_SIZE - 1));
    return &arena->metas[(a - (uintptr_t)arena) >> GC_SPAN_SHIFT];
}

/*
 * a span of the class `sc` with free slots, owned by `owner`. `epoch` is the
 * caller's current collection cycle: an empty span taken here is stamped
 * with it (nothing to sweep, §7.2). A partial span is detached as-is, even
 * with a lagging sweep_epoch: the caller sweeps it before use (sweep-on-take,
 * §7.1); this file never sweeps or re-stamps a partial span
 */
GCSpan *gc_span_get(GCSpanHeap *h, int sc, int owner, uint32_t epoch);
/* give back a span: to the empty, partial or full list as its nfree says */
void gc_span_put(GCSpanHeap *h, GCSpan *s);

/* a zeroed slot (header address) of the owned span `s`, NULL if full */
void *gc_span_alloc_slot(GCSpan *s);
/* push the slot back to the freelist of `s` */
void gc_span_free_slot(GCSpan *s, void *slot);

/* madvise the ready empty spans beyond `keep` bytes; returns their count */
size_t gc_span_release_empty(GCSpanHeap *h, size_t keep);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_GCSPAN_H_ */