/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "heap.h"
#include "testhelp.h"

#define N 1000

/* deterministic pseudo-random values, with duplicates and negatives */
static int value_of(int i) { return (i * 7919) % 257 - 128; }

/* ascending order: a min-heap */
static int cmp_asc(int a, int b, void *arg)
{
    (void)arg;
    return (a > b) - (a < b);
}

/* descending order: a max-heap */
static int cmp_desc(int a, int b, void *arg) { return cmp_asc(b, a, arg); }

/* the ints are indexes into this table, ordered by the keys they point to */
static long keys[N];

static int cmp_by_key(int a, int b, void *arg)
{
    long *k = arg;
    return (k[a] > k[b]) - (k[a] < k[b]);
}

/* Is no value before its parent in the compare order */
static int heap_valid(Heap *heap)
{
    for (int i = 1; i < heap->size; i++) {
        if (heap->cmp(heap->data[i], heap->data[(i - 1) / 2], heap->arg) < 0) return 0;
    }
    return 1;
}

static void fill(Heap *heap)
{
    for (int i = 0; i < N; i++) heap_push(heap, value_of(i));
}

/* Pop everything and check that no value comes before the previous one */
static int drain_ordered(Heap *heap, int expect)
{
    int count = 0, ok = 1, prev = 0, v;
    while (heap_pop(heap, &v) == 0) {
        if (count > 0 && heap->cmp(v, prev, heap->arg) < 0) ok = 0;
        prev = v;
        count++;
    }
    return ok && count == expect;
}

static void test_empty(void)
{
    Heap heap;
    heap_init(&heap, cmp_asc, NULL);
    int v = 7;
    test_cond("Create an empty heap", heap_empty(&heap) && heap_size(&heap) == 0);
    test_cond("Top of an empty heap fails", heap_top(&heap, &v) == -1 && v == 7);
    test_cond("Pop from an empty heap fails", heap_pop(&heap, &v) == -1 && v == 7);
    Heap *nil = NULL;
    test_cond("A NULL heap is empty", heap_empty(nil) && heap_size(nil) == 0);
    heap_fini(&heap);
}

static void test_min(void)
{
    Heap heap = HEAP_INIT(cmp_asc, NULL);
    fill(&heap);
    int v = 0;
    test_cond("Min-heap holds every value in order", heap_size(&heap) == N && heap_valid(&heap));
    test_cond("Min-heap top is the smallest value", heap_top(&heap, &v) == 0 && v == -128);
    test_cond("Top does not remove", heap_size(&heap) == N);
    test_cond("Capacity is a power of two", heap_capacity(&heap) == 1024);
    test_cond("Min-heap pops in ascending order", drain_ordered(&heap, N));
    heap_fini(&heap);
}

static void test_max(void)
{
    Heap heap = HEAP_INIT(cmp_desc, NULL);
    fill(&heap);
    int v = 0;
    test_cond("Max-heap holds every value in order", heap_size(&heap) == N && heap_valid(&heap));
    test_cond("Max-heap top is the largest value", heap_top(&heap, &v) == 0 && v == 128);
    test_cond("Max-heap pops in descending order", drain_ordered(&heap, N));
    heap_fini(&heap);
}

static void test_mixed(void)
{
    Heap heap = HEAP_INIT(cmp_asc, NULL);
    /* interleave pushes and pops; pop with NULL drops the value */
    int pushed = 0, popped = 0, ok = 1;
    for (int i = 0; i < N; i++) {
        heap_push(&heap, value_of(i));
        pushed++;
        if (i % 3 == 2) {
            ok = ok && heap_pop(&heap, NULL) == 0;
            popped++;
        }
        ok = ok && heap_valid(&heap);
    }
    test_cond("Interleaved push and pop keep the order", ok && heap_size(&heap) == pushed - popped);
    test_cond("Pops in order after interleaving", drain_ordered(&heap, pushed - popped));
    heap_fini(&heap);
}

static void test_clear_and_fini(void)
{
    Heap heap = HEAP_INIT(cmp_desc, NULL);
    fill(&heap);
    int cap = heap_capacity(&heap);
    heap_clear(&heap);
    test_cond("Clear empties the heap and keeps memory",
              heap_empty(&heap) && heap_capacity(&heap) == cap);
    fill(&heap);
    test_cond("Values can be pushed again after clear", heap_valid(&heap) && heap_size(&heap) == N);
    heap_fini(&heap);
    test_cond("Fini releases the buffer", heap.data == NULL && heap_capacity(&heap) == 0);
}

static void test_index(void)
{
    /* the heap holds indexes; the order comes from the table they index */
    for (int i = 0; i < N; i++) keys[i] = (long)value_of(i) * 1000000007L;
    Heap heap = HEAP_INIT(cmp_by_key, keys);
    for (int i = 0; i < N; i++) heap_push(&heap, i);

    int top = -1, ok = 1;
    heap_top(&heap, &top);
    for (int i = 0; i < N; i++) ok = ok && keys[top] <= keys[i];
    test_cond("Index heap top points to the smallest key", ok && heap_valid(&heap));
    test_cond("Index heap pops indexes in key order", drain_ordered(&heap, N));
    heap_fini(&heap);
}

int main(void)
{
    test_empty();
    test_min();
    test_max();
    test_mixed();
    test_clear_and_fini();
    test_index();
    test_report();
    return __failed_tests ? 1 : 0;
}
