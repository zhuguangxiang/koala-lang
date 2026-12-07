/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "heap.h"
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HEAP_INIT_CAPACITY 16

/* Does value `a` belong above value `b` */
static inline int heap_before(Heap *heap, int a, int b) { return heap->cmp(a, b, heap->arg) < 0; }

static void heap_grow(Heap *heap)
{
    int capacity = heap->capacity ? heap->capacity * 2 : HEAP_INIT_CAPACITY;
    int *data = malloc(capacity * (int)sizeof(int));
    if (heap->size > 0) memcpy(data, heap->data, heap->size * sizeof(int));
    free(heap->data);
    heap->data = data;
    heap->capacity = capacity;
}

/* Move the value at i up while it belongs above its parent */
static void heap_sift_up(Heap *heap, int i)
{
    int value = heap->data[i];
    while (i > 0) {
        int parent = (i - 1) / 2;
        if (!heap_before(heap, value, heap->data[parent])) break;
        heap->data[i] = heap->data[parent];
        i = parent;
    }
    heap->data[i] = value;
}

/* Move the value at i down while a child belongs above it */
static void heap_sift_down(Heap *heap, int i)
{
    int value = heap->data[i];
    for (;;) {
        int child = 2 * i + 1;
        if (child >= heap->size) break;
        int right = child + 1;
        if (right < heap->size && heap_before(heap, heap->data[right], heap->data[child]))
            child = right;
        if (!heap_before(heap, heap->data[child], value)) break;
        heap->data[i] = heap->data[child];
        i = child;
    }
    heap->data[i] = value;
}

void heap_push(Heap *heap, int value)
{
    if (heap->size == heap->capacity) heap_grow(heap);
    int i = heap->size++;
    heap->data[i] = value;
    heap_sift_up(heap, i);
}

int heap_pop(Heap *heap, int *value)
{
    if (heap_empty(heap)) return -1;
    if (value) *value = heap->data[0];
    int last = --heap->size;
    if (last > 0) {
        heap->data[0] = heap->data[last];
        heap_sift_down(heap, 0);
    }
    return 0;
}

int heap_top(Heap *heap, int *value)
{
    if (heap_empty(heap)) return -1;
    if (value) *value = heap->data[0];
    return 0;
}

#ifdef __cplusplus
}
#endif
