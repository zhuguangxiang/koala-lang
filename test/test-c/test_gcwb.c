/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <stdint.h>
#include <stdlib.h>
#include "gcwb.h"
#include "testhelp.h"

/* push fills the owner buffer, flush submits it, the GC takes and returns it,
 * and the next flush reuses the pooled buffer (design §3.4) */
static void test_push_and_flush(void)
{
    WBCache *cur = NULL;
    for (int i = 0; i < GC_WB_CAPACITY; i++)
        gc_wb_push(&cur, (void *)(uintptr_t)(i + 1));
    test_cond("push: initial buffer allocated", cur != NULL);
    test_cond("push: filled to capacity", cur->n == GC_WB_CAPACITY);
    test_cond("push: records in order",
              cur->objs[0] == (void *)1 &&
              cur->objs[GC_WB_CAPACITY - 1] == (void *)(uintptr_t)GC_WB_CAPACITY);
    test_cond("push: nothing submitted before full", gc_wb_filled_count() == 0);

    /* one more record triggers flush + replacement */
    WBCache *full = cur;
    gc_wb_push(&cur, (void *)(uintptr_t)(GC_WB_CAPACITY + 1));
    test_cond("flush: full buffer submitted", gc_wb_filled_count() == 1);
    test_cond("flush: current replaced", cur != full && cur->n == 1);
    test_cond("flush: new record present",
              cur->objs[0] == (void *)(uintptr_t)(GC_WB_CAPACITY + 1));

    /* the GC thread consumes the filled buffer */
    WBCache *taken = gc_wb_take_filled();
    test_cond("take: gets the submitted buffer", taken == full && taken->n == GC_WB_CAPACITY);
    test_cond("take: queue now empty", gc_wb_filled_count() == 0);
    test_cond("take: none left", gc_wb_take_filled() == NULL);

    /* return it to the free pool */
    gc_wb_return(taken);
    test_cond("return: pooled and reset", gc_wb_free_count() == 1 && taken->n == 0);

    /* fill the current buffer and flush again: replacement reuses the pool */
    for (int i = cur->n; i < GC_WB_CAPACITY; i++)
        gc_wb_push(&cur, (void *)(uintptr_t)(i + 1));
    gc_wb_push(&cur, (void *)(uintptr_t)0xdead);
    test_cond("reuse: replacement comes from pool", cur == taken);
    test_cond("reuse: pool drained", gc_wb_free_count() == 0);
    test_cond("reuse: second buffer submitted", gc_wb_filled_count() == 1);

    /* cleanup: free the current buffer and the submitted one */
    free(cur);
    free(gc_wb_take_filled());
}

/* flushing an empty or NULL buffer is a no-op; a non-empty one is submitted */
static void test_empty_flush(void)
{
    WBCache *cur = NULL;
    gc_wb_flush(&cur);
    test_cond("flush: NULL is no-op", cur == NULL && gc_wb_filled_count() == 0);

    gc_wb_push(&cur, (void *)1);
    WBCache *b = cur;
    gc_wb_flush(&cur);
    test_cond("flush: non-empty submitted", gc_wb_filled_count() == 1 && cur != b && cur->n == 0);

    free(cur);
    free(gc_wb_take_filled());
}

/* pool+malloc exhaustion sets force_full and preserves the records (§9.1) */
static void test_exhaustion(void)
{
    gc_wb_force_full_reset();
    gc_wb_set_fault(1);

    /* initial allocation fails: force_full, no buffer */
    WBCache *cur = NULL;
    gc_wb_push(&cur, (void *)1);
    test_cond("exhaust: alloc failure sets force_full", gc_wb_force_full_get() == 1);
    test_cond("exhaust: no buffer on alloc failure", cur == NULL);

    /* fill a buffer normally, then fail the replacement */
    gc_wb_force_full_reset();
    gc_wb_set_fault(0);
    for (int i = 0; i < GC_WB_CAPACITY; i++)
        gc_wb_push(&cur, (void *)(uintptr_t)(i + 1));
    WBCache *full = cur;
    test_cond("exhaust: buffer filled", cur->n == GC_WB_CAPACITY);

    gc_wb_set_fault(1);
    gc_wb_push(&cur, (void *)(uintptr_t)0xbeef);
    test_cond("exhaust: full flush failure sets force_full", gc_wb_force_full_get() == 1);
    test_cond("exhaust: buffer unchanged", cur == full && cur->n == GC_WB_CAPACITY);
    test_cond("exhaust: records preserved", cur->objs[0] == (void *)1);
    test_cond("exhaust: nothing submitted", gc_wb_filled_count() == 0);

    /* a further push must not overwrite the preserved records */
    gc_wb_push(&cur, (void *)(uintptr_t)0xffff);
    test_cond("exhaust: no overwrite when full",
              cur->n == GC_WB_CAPACITY &&
              cur->objs[GC_WB_CAPACITY - 1] == (void *)(uintptr_t)GC_WB_CAPACITY);

    gc_wb_set_fault(0);
    free(cur);
    gc_wb_force_full_reset();
}

/* force_full is monotonic within a cycle; only the GC resets it */
static void test_force_full_monotonic(void)
{
    gc_wb_force_full_reset();
    test_cond("force_full: starts clear", gc_wb_force_full_get() == 0);
    gc_wb_force_full();
    gc_wb_force_full();
    test_cond("force_full: set idempotent", gc_wb_force_full_get() == 1);
    gc_wb_force_full_reset();
    test_cond("force_full: reset by GC", gc_wb_force_full_get() == 0);
}

int main(void)
{
    gc_wb_init();
    test_push_and_flush();
    test_empty_flush();
    test_exhaustion();
    test_force_full_monotonic();
    gc_wb_fini();
    test_report();
    return 0;
}