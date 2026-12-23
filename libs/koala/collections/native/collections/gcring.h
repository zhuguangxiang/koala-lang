/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GCRING_H_
#define _KOALA_GCRING_H_

#include "gc.h"
#include "object.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * GcRing is a double-ended circular buffer of TValue, the GC-safe counterpart
 * of common/ring.h for the collections containers (design §8.5).
 *
 * The storage is a scannable GC VALUES block, not malloc'd memory: the
 * collector may scan it concurrently with the mutator, so it is never
 * realloc'd or freed by hand. Growth publishes a new block through
 * gc_wb_store_ptr (shading the old one) and leaves the old block to the sweep.
 *
 * The `index`-th live element sits in slot `(head + index) & (capacity - 1)`,
 * so `capacity` is zero or a power of two. Both ends are strictly O(1);
 * inserting or removing in the middle is O(n) and flattens the ring first.
 *
 * SATB: the whole block is scanned, not just the live range, so a popped slot
 * keeps its old value covered until a later push overwrites it. Every write
 * into a slot therefore goes through gc_wb_values_store / gc_wb_values_move,
 * which shade the old content when the block is not black yet (§3.3 C2).
 */
typedef struct _GcRing {
    /* logical GC host (the deque/queue object): gc_wb_store_ptr checks its
     * color when swapping the storage block (§8.5 C3) */
    Object *owner;
    /* scannable GC VALUES block, NULL before the first push */
    TValue *array;
    /* total slots, zero or a power of two */
    int capacity;
    /* live slots */
    int size;
    /* slot index of the front element */
    int head;
} GcRing;

#define GCRING_MINIMUM_CAPACITY 4

/* Drop the storage: the pointer barrier shades the block (every element enters
 * the snapshot) and the sweep reclaims it. Never freed here. */
static inline void gcring_clear(GcRing *r)
{
    gc_wb_store_ptr(r->owner, (void **)&r->array, NULL);
    r->capacity = 0;
    r->size = 0;
    r->head = 0;
}

/* Initialize an empty ring owned by `owner`. A re-initialization drops the old
 * block through the barrier, so no reference is lost unshaded. */
static inline void gcring_init(GcRing *r, Object *owner)
{
    r->owner = owner;
    gcring_clear(r);
}

/* Number of live elements. */
static inline int gcring_size(GcRing *r) { return r->size; }

/* Whether the ring holds no element. */
static inline int gcring_empty(GcRing *r) { return r->size == 0; }

/* internal: slot mask, capacity is a power of two */
static inline int gcring_mask(GcRing *r) { return r->capacity - 1; }

/* internal: real slot index of the `index`-th live element */
static inline int gcring_slot(GcRing *r, int index) { return (r->head + index) & gcring_mask(r); }

/* Pointer to the live element at `index`, NULL when out of range. */
static inline TValue *gcring_at(GcRing *r, int index)
{
    if (!r->array) return NULL;
    if (index < 0 || index >= r->size) return NULL;
    return &r->array[gcring_slot(r, index)];
}

/*
 * Make room for `extra` more elements, flattening the live range into a fresh
 * block. The new block is black-new (§3.3), so copying into it needs no
 * barrier; publishing it shades the old block unless the owner is black.
 */
static inline void gcring_expand(GcRing *r, int extra)
{
    int need = r->size + extra;
    if (need <= r->capacity) return;

    int capacity = r->capacity;
    if (capacity == 0) capacity = GCRING_MINIMUM_CAPACITY;
    while (capacity < need) capacity <<= 1;

    /* only the owner is a GC object; the ring itself is embedded in it */
    Object *owner = r->owner;
    kl_gc_protect(&owner);

    TValue *array = gc_alloc_values(capacity);
    if (r->size > 0) {
        /* the live range may straddle the end of the block: copy two pieces */
        int first = MIN(r->size, r->capacity - r->head);
        memcpy(array, r->array + r->head, first * sizeof(TValue));
        if (r->size > first) {
            memcpy(array + first, r->array, (r->size - first) * sizeof(TValue));
        }
    }

    gc_wb_store_ptr(r->owner, (void **)&r->array, array);
    r->capacity = capacity;
    r->head = 0;
}

/*
 * Move the live range to slot zero so the O(n) operations can shift it with a
 * single move. A contiguous range slides down in place. A wrapped one is
 * flattened into a fresh block rather than juggling a temporary buffer: the
 * copy needs no barrier (black-new) and publishing shades the old block.
 */
static inline void gcring_flatten(GcRing *r)
{
    if (r->head == 0 || r->size == 0) {
        r->head = 0;
        return;
    }

    int first = MIN(r->size, r->capacity - r->head);
    if (first == r->size) {
        /* contiguous already: slide down, shading the destination range */
        gc_wb_values_move(r->array, r->array, r->array + r->head, first);
        r->head = 0;
        return;
    }

    Object *owner = r->owner;
    kl_gc_protect(&owner);

    TValue *array = gc_alloc_values(r->capacity);
    memcpy(array, r->array + r->head, first * sizeof(TValue));
    memcpy(array + first, r->array, (r->size - first) * sizeof(TValue));
    gc_wb_store_ptr(r->owner, (void **)&r->array, array);
    r->head = 0;
}

/* Append one element at the back. O(1) amortized. */
static inline void gcring_push_back(GcRing *r, TValue value)
{
    gcring_expand(r, 1);
    int slot = gcring_slot(r, r->size);
    gc_wb_values_store(r->array, &r->array[slot], value);
    ++r->size;
}

/* Prepend one element at the front. O(1) amortized. */
static inline void gcring_push_front(GcRing *r, TValue value)
{
    gcring_expand(r, 1);
    /* `+ capacity - 1` instead of `- 1`, so the operand stays positive */
    r->head = (r->head + r->capacity - 1) & gcring_mask(r);
    gc_wb_values_store(r->array, &r->array[r->head], value);
    ++r->size;
}

/* Pop the front element into `out` (optional). 0 on success, -1 when empty.
 * No shade: the value stays physically in the block, which is scanned whole. */
static inline int gcring_pop_front(GcRing *r, TValue *out)
{
    if (r->size == 0) return -1;

    if (out) *out = r->array[r->head];
    r->head = (r->head + 1) & gcring_mask(r);
    --r->size;
    return 0;
}

/* Pop the back element into `out` (optional). 0 on success, -1 when empty. */
static inline int gcring_pop_back(GcRing *r, TValue *out)
{
    if (r->size == 0) return -1;

    int slot = gcring_slot(r, r->size - 1);
    if (out) *out = r->array[slot];
    --r->size;
    return 0;
}

/* Peek the front element, NULL when empty. */
static inline TValue *gcring_peek_front(GcRing *r)
{
    if (r->size == 0) return NULL;
    return &r->array[r->head];
}

/* Peek the back element, NULL when empty. */
static inline TValue *gcring_peek_back(GcRing *r)
{
    if (r->size == 0) return NULL;
    return &r->array[gcring_slot(r, r->size - 1)];
}

/*
 * Insert `value` at `index` (relative to the front, may equal size to append).
 * O(n): the ring is flattened first so the tail shifts with a single move.
 * 0 on success, -1 when `index` is out of range.
 */
static inline int gcring_insert(GcRing *r, int index, TValue value)
{
    if (index < 0 || index > r->size) return -1;

    /* may grow, which flattens the ring already */
    gcring_expand(r, 1);
    gcring_flatten(r);

    if (index < r->size) {
        gc_wb_values_move(r->array, r->array + index + 1, r->array + index, r->size - index);
    }
    gc_wb_values_store(r->array, &r->array[index], value);
    ++r->size;
    return 0;
}

/*
 * Remove the element at `index` into `out` (optional). O(n), for the same
 * reason as gcring_insert. 0 on success, -1 when out of range.
 */
static inline int gcring_remove(GcRing *r, int index, TValue *out)
{
    if (index < 0 || index >= r->size) return -1;

    gcring_flatten(r);

    if (out) *out = r->array[index];
    if (index + 1 < r->size) {
        gc_wb_values_move(r->array, r->array + index, r->array + index + 1, r->size - index - 1);
    }
    --r->size;
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_GCRING_H_ */
