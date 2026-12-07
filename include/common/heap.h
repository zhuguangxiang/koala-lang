/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_HEAP_H_
#define _KOALA_HEAP_H_

#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Heap is a binary heap of int values kept in one array. An int stands for
 * a node of the user, e.g. an index into the user's own table.
 *
 * The order comes from the compare function: cmp(a, b, arg) < 0 means `a`
 * belongs above `b`. Ascending order gives a min-heap, descending order a
 * max-heap. `arg` is passed through, e.g. the table the ints index into.
 *
 * Index arithmetic: parent (i - 1) / 2, children 2i + 1 and 2i + 2.
 */
typedef int (*HeapCompareFunc)(int a, int b, void *arg);

typedef struct _Heap {
    /* value array */
    int *data;
    /* total slots */
    int capacity;
    /* used slots */
    int size;
    /* order of the values */
    HeapCompareFunc cmp;
    /* passed to cmp */
    void *arg;
} Heap;

#define HEAP_INIT(cmp, arg) { NULL, 0, 0, (cmp), (arg) }

/* Initialize an empty heap */
static inline void heap_init(Heap *heap, HeapCompareFunc cmp, void *arg)
{
    heap->data = NULL;
    heap->capacity = 0;
    heap->size = 0;
    heap->cmp = cmp;
    heap->arg = arg;
}

/* Finalize a heap */
static inline void heap_fini(Heap *heap)
{
    if (!heap) return;
    free(heap->data);
    heap->data = NULL;
    heap->capacity = 0;
    heap->size = 0;
}

/* Clear a heap, no free memory */
static inline void heap_clear(Heap *heap) { heap->size = 0; }

/* Get the number of values */
static inline int heap_size(Heap *heap) { return heap ? heap->size : 0; }

/* Check whether the heap is empty */
static inline int heap_empty(Heap *heap) { return heap_size(heap) == 0; }

/* Get the capacity */
static inline int heap_capacity(Heap *heap) { return heap ? heap->capacity : 0; }

/* Insert a value */
void heap_push(Heap *heap, int value);

/* Remove the top value (the first in the compare order) and store it in
 * *value when value is not NULL. Return 0, or -1 when empty. */
int heap_pop(Heap *heap, int *value);

/* Store the top value in *value without removing it. Return 0, or -1 when
 * empty. */
int heap_top(Heap *heap, int *value);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_HEAP_H_ */
