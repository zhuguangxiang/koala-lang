/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gcnb.h"
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

void gc_nb_init(NewBlackBuffer *nb)
{
    nb->head = NULL;
    nb->tail = NULL;
}

void gc_nb_free_chunks(NBChunk *c)
{
    while (c) {
        NBChunk *n = c->next;
        free(c);
        c = n;
    }
}

void gc_nb_fini(NewBlackBuffer *nb)
{
    gc_nb_free_chunks(nb->head);
    nb->head = NULL;
    nb->tail = NULL;
}

NewBlackBuffer *gc_nb_new(void)
{
    NewBlackBuffer *nb = malloc(sizeof(NewBlackBuffer));
    if (nb) gc_nb_init(nb);
    return nb;
}

void gc_nb_delete(NewBlackBuffer *nb)
{
    if (!nb) return;
    gc_nb_fini(nb);
    free(nb);
}

/* malloc a chunk with an empty header (count 0, next NULL), NULL on failure;
 * entries are uninitialized but only entries[0..count) are ever read */
#ifdef GC_NB_TEST_FAIL
/* test-only fault injection (test_gc_cycle): nonzero makes every later
 * chunk allocation fail, driving the real failure path in gc_nb_push */
_Atomic int gc_nb_test_fail_alloc;
/* test-only: called on the chunk-failure branch right before force_full is
 * set, so a test can line up several P on their real set operation */
void (*gc_nb_test_fail_hook)(void);
#endif

static NBChunk *gc_nb_alloc_chunk(void)
{
#ifdef GC_NB_TEST_FAIL
    if (atomic_load_explicit(&gc_nb_test_fail_alloc, memory_order_relaxed)) return NULL;
#endif
    NBChunk *c = malloc(sizeof(NBChunk));
    if (c) {
        c->next = NULL;
        c->count = 0;
    }
    return c;
}

void gc_nb_push(NewBlackBuffer *nb, void *ptr, _Atomic int *force_full)
{
    /* the cycle is already being abandoned: the full STW re-mark rediscovers
     * every object from the roots, so registration is no longer required */
    if (atomic_load_explicit(force_full, memory_order_acquire)) return;

    NBChunk *t = nb->tail;
    if (!t || t->count == GC_NB_CAP) {
        NBChunk *nc = gc_nb_alloc_chunk();
        if (!nc) {
            /* keep the already-registered chunks; the fallback re-marks from
             * scratch, so dropping this one record is safe */
#ifdef GC_NB_TEST_FAIL
            if (gc_nb_test_fail_hook) gc_nb_test_fail_hook();
#endif
            atomic_store_explicit(force_full, 1, memory_order_release);
            return;
        }
        if (t) {
            t->next = nc;
        } else {
            nb->head = nc;
        }
        nb->tail = nc;
        t = nc;
    }
    t->entries[t->count++] = ptr;
}

NBChunk *gc_nb_take(NewBlackBuffer *nb)
{
    NBChunk *c = nb->head;
    nb->head = NULL;
    nb->tail = NULL;
    return c;
}

size_t gc_nb_count(const NewBlackBuffer *nb)
{
    size_t n = 0;
    for (NBChunk *c = nb->head; c; c = c->next) n += c->count;
    return n;
}

#ifdef __cplusplus
}
#endif