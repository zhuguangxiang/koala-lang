/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/* Deep C recursion on a fiber stack, split out of test_fiber.c: it needs a
 * larger task C stack than the default. ASan redzones grow the recurse frame
 * from 304 to 448 bytes, so 1500 levels need ~656K and overflow the default
 * 512K task stack (issue-147, introduced when 10079993 cut 8M -> 512K).
 * kl_g_config reads the environment once per process and caches it, so the
 * larger stack must be set in a separate executable's main(). */

#include "co/co_internal.h"
#include <stdint.h>
#include <stdlib.h>
#include "testhelp.h"

static FiberContext main_ctx;
static RegionPool pool;

static FiberContext deep_ctx;
static long deep_result;

static long recurse(long n)
{
    long pad[32];
    pad[0] = n;
    if (n == 0) return pad[0];
    return recurse(n - 1) + pad[0];
}

static void deep_fn(void *arg)
{
    deep_result = recurse(1500);
    kl_g_ctx_switch(&deep_ctx, &main_ctx);
    abort();
}

static void test_deep_recursion(void)
{
    Region *r = kl_g_stack_get(&pool);
    kl_g_ctx_init(&deep_ctx, r->mid, deep_fn, NULL);
    kl_g_ctx_switch(&main_ctx, &deep_ctx);
    test_cond("1500-deep C recursion on a 2M task fiber stack",
              deep_result == 1500 * 1501 / 2);
    kl_g_stack_recycle(&pool, r);
}

int main(void)
{
    /* before the first kl_g_config: 2M fits 1500 levels even under ASan */
    setenv("KOALA_CO_CSTACK", "2M", 1);
    test_deep_recursion();
    kl_g_stack_pool_fini(&pool);
    test_report();
    return __failed_tests ? 1 : 0;
}
