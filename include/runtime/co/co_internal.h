/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_CO_INTERNAL_H_
#define _KOALA_CO_INTERNAL_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Stackful coroutine primitives.
 *
 * Each coroutine owns one mmap Region holding both stacks:
 *
 *  low address                                                        high address
 *  ┌───────┬──────────────────────────────┬──────────────────────────────────────┐
 *  │ guard │   C stack (grows down) <──── │ ────> VM TValue stack (grows up)     │
 *  │ page  │ c_stack_limit = lo+G+margin  │ stack_base = mid    stack_limit = hi │
 *  └───────┴──────────────────────────────┴──────────────────────────────────────┘
 *
 * The guard page is installed with MADV_GUARD_INSTALL when available (Linux
 * >= 6.13): it stays mapped as a PTE marker, so neighbouring regions merge
 * into one VMA and the page cannot be occupied by an unrelated mmap. Older
 * kernels fall back to mprotect(PROT_NONE) (two VMAs per region). See
 * region_guard in co/co_stack.c and issues/done/issue-140.md.
 *
 * A switch saves only the callee-saved state of the platform ABI and happens
 * only inside a native C call, which is a GC safepoint.
 *
 * Architecture-specific parts live in src/runtime/co/co_ctx_<arch>.c
 * (initial frame, kl_g_ctx_init) and co_ctx_<arch>.S (kl_g_ctx_switch,
 * kl_g_ctx_trampoline); CMake picks them by CMAKE_SYSTEM_PROCESSOR.
 * Supported: x86_64 (System V).
 */

/* saved stack pointer of a suspended coroutine; first field read by the asm */
typedef struct _FiberContext {
    void *stack_pointer;
} FiberContext;

typedef struct _Region {
    /* mapping start (guard page when enabled) */
    char *lo;
    /* mapping end, VM stack limit */
    char *hi;
    /* C stack top / VM stack base */
    char *mid;
    /* total mapping bytes */
    size_t size;
    /* guard bytes, 0 or one page */
    size_t guard;
    /* C stack bytes, mid - lo - guard */
    size_t c_size;
    /* VM stack bytes, hi - mid */
    size_t vm_size;
    /* per-region overflow margin: min(KOALA_CO_CMARGIN, usable C stack / 2),
     * so a tiny configured stack is not entirely reserved by the margin */
    size_t c_margin;
    /* valgrind stack id, -1 when not registered */
    int vg_id;
    /* main-G region (KOALA_MAIN_CSTACK): recycled by munmap, never pooled */
    int no_pool;
    /* pool free list */
    struct _Region *next;
} Region;

/* Free regions kept for reuse, one pool per Processor (no locking). */
typedef struct _RegionPool {
    /* free list, linked by Region.next */
    Region *free;
    /* regions on the free list, at most KOALA_CO_POOL */
    int count;
} RegionPool;

/* Read the region sizes from the environment, at startup before any thread
 * runs; the region functions call it too, it runs once
 */
void kl_g_config(void);

/* Allocate a fresh task region (mmap, guard page, lazy commitment),
 * C stack sized by KOALA_CO_CSTACK. */
Region *kl_g_stack_new(void);

/* Allocate the main-G region, C stack sized by KOALA_MAIN_CSTACK (default
 * 8M); kl_g_stack_recycle unmaps it instead of pooling it. */
Region *kl_g_stack_new_main(void);

/* Return a region to the pool (madvise DONTNEED) or munmap it when the pool is full. */
void kl_g_stack_recycle(RegionPool *pool, Region *r);

/* Get a region from the pool, or allocate a fresh one. */
Region *kl_g_stack_get(RegionPool *pool);

/* Free every pooled region. */
void kl_g_stack_pool_fini(RegionPool *pool);

/* The configured C-stack margin (KOALA_CO_CMARGIN). Each region clamps it
 * to half of its usable C stack; use Region.c_margin for the effective one. */
size_t kl_g_c_margin(void);

/* Build the initial frame of a fiber so that kl_g_ctx_switch "returns" into
 * fn(arg) via kl_g_ctx_trampoline. `top` is the 16-byte-aligned C stack top
 * (region->mid). The entry function must never return.
 */
void kl_g_ctx_init(FiberContext *ctx, void *top, void (*fn)(void *), void *arg);

/* Save the current context into `from` and resume `to`. Only callee-saved
 * registers are preserved; the caller's C frame stays on its own stack.
 * Defined in co_ctx_x86_64.S.
 */
void kl_g_ctx_switch(FiberContext *from, FiberContext *to);

/* First entry of a new fiber: calls fn(arg) saved by kl_g_ctx_init in
 * callee-saved registers of the architecture.
 */
void kl_g_ctx_trampoline(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_CO_INTERNAL_H_ */
