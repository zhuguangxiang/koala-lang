/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* MAP_ANONYMOUS, MAP_STACK */
#endif
#include "co/co_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "log.h"

#if defined(__has_include)
#if __has_include(<valgrind/valgrind.h>)
#include <valgrind/valgrind.h>
#define KOALA_HAVE_VALGRIND 1
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* sizes, configurable through the environment (bytes, K/M/G suffix allowed) */
typedef struct _CoConfig {
    size_t c_size;      /* KOALA_CO_CSTACK, task C stack: the interpreter recurses on it */
    size_t main_c_size; /* KOALA_MAIN_CSTACK, default 8M: C stack of the main G only */
    size_t c_margin;    /* KOALA_CO_CMARGIN, default 64K; clamped per region */
    size_t vm_size;  /* KOALA_CO_VMSTACK, default 2M */
    int guard;       /* KOALA_CO_GUARD, default 1 */
    int pool_max;    /* KOALA_CO_POOL, default 256 */
    size_t page;
} CoConfig;

static CoConfig co_cfg;
static int co_cfg_ready;

/* bytes, or with K/M/G suffix */
static size_t co_parse_size(const char *s, size_t dflt)
{
    if (!s || !*s) return dflt;
    char *end;
    unsigned long long n = strtoull(s, &end, 10);
    int shift = 0;
    switch (*end) {
        case 'K':
        case 'k':
            shift = 10;
            break;
        case 'M':
        case 'm':
            shift = 20;
            break;
        case 'G':
        case 'g':
            shift = 30;
            break;
        default:
            break;
    }
    if (n == 0) return dflt;
    return (size_t)n << shift;
}

void kl_g_config(void)
{
    /* the first call happens on the main thread before any worker starts
     * (kl_g_spawn_main); a racing later call would write identical values */
    if (__atomic_load_n(&co_cfg_ready, __ATOMIC_ACQUIRE)) return;
    co_cfg.page = (size_t)sysconf(_SC_PAGESIZE);
    /* 512K fits ~1800 interpreter levels (release, ~230 bytes/level; debug
     * frames are larger, ~300 levels) and usually shares one page-table page
     * between the guard and the stack top; the main G keeps 8M below.
     * region_new additionally shares one data page between the C-stack top
     * and the VM-stack base, so an idle G costs one physical page */
    co_cfg.c_size = co_parse_size(getenv("KOALA_CO_CSTACK"), 512 * 1024);
    co_cfg.main_c_size = co_parse_size(getenv("KOALA_MAIN_CSTACK"), 8 * 1024 * 1024);
    co_cfg.c_margin = co_parse_size(getenv("KOALA_CO_CMARGIN"), 64 * 1024);
    co_cfg.vm_size = co_parse_size(getenv("KOALA_CO_VMSTACK"), 2 * 1024 * 1024);
    const char *guard = getenv("KOALA_CO_GUARD");
    co_cfg.guard = guard ? atoi(guard) != 0 : 1;
    const char *pool = getenv("KOALA_CO_POOL");
    co_cfg.pool_max = pool ? atoi(pool) : 256;
    if (co_cfg.pool_max < 0) co_cfg.pool_max = 0;
    /* keep both stacks page aligned, the VM stack a multiple of TValue (16) */
    co_cfg.c_size = (co_cfg.c_size + co_cfg.page - 1) & ~(co_cfg.page - 1);
    co_cfg.main_c_size = (co_cfg.main_c_size + co_cfg.page - 1) & ~(co_cfg.page - 1);
    co_cfg.vm_size = (co_cfg.vm_size + co_cfg.page - 1) & ~(co_cfg.page - 1);
    /* c_margin is clamped per region in region_new: task and main stacks
     * have different sizes, a global clamp against the task size would
     * still let the margin swallow a small KOALA_MAIN_CSTACK */
    __atomic_store_n(&co_cfg_ready, 1, __ATOMIC_RELEASE);
}

/* Install the guard page. Prefer MADV_GUARD_INSTALL (Linux >= 6.13): the page
 * stays mapped with a PTE marker, so it does not split the VMA (adjacent
 * regions merge, keeping live-G count far below vm.max_map_count) and no
 * unrelated mmap can ever occupy it. Access still faults with SIGSEGV.
 * Older kernels fail with EINVAL/ENOSYS; fall back to mprotect(PROT_NONE),
 * which costs a second VMA per region (cap ~ vm.max_map_count / 2 regions).
 * The probe result is cached; a racing first call is benign: both outcomes
 * are idempotent on a fresh page and threads store the same value (relaxed
 * atomics keep TSan quiet).
 */
static int co_guard_madv = -1; /* -1 unprobed, 1 madvise works, 0 use mprotect */

static void region_guard(void *p, size_t page)
{
#ifdef MADV_GUARD_INSTALL
    if (__atomic_load_n(&co_guard_madv, __ATOMIC_RELAXED) != 0) {
        if (madvise(p, page, MADV_GUARD_INSTALL) == 0) {
            __atomic_store_n(&co_guard_madv, 1, __ATOMIC_RELAXED);
            return;
        }
        __atomic_store_n(&co_guard_madv, 0, __ATOMIC_RELAXED);
    }
#endif
    if (mprotect(p, page, PROT_NONE) != 0) {
        log_warn("fiber: guard mprotect failed (%s): C-stack overflow may corrupt memory",
                 strerror(errno));
    }
}

static Region *region_new(size_t c_size)
{
    size_t guard = 0;
    if (co_cfg.guard) guard = co_cfg.page;
    size_t total = guard + c_size + co_cfg.vm_size;
    void *p = mmap(NULL, total, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (p == MAP_FAILED) {
        log_fatal("fiber: mmap %zu bytes failed", total);
        return NULL;
    }
    /* C-stack top and VM-stack base share one physical page: an idle G
     * touches one page instead of two. mid sits inside the boundary page,
     * leaving its lower 3/4 to the C stack and its upper 1/4 to the VM
     * stack; the mapping size is unchanged. page/4 is a multiple of 16,
     * so mid stays aligned for FiberFrame and TValue alike. c_size and
     * vm_size report the usable sizes, keeping mid == lo + guard + c_size
     * and hi == mid + vm_size. */
    size_t vm_head = co_cfg.page / 4;
    Region *r = malloc(sizeof(*r));
    r->lo = p;
    r->hi = (char *)p + total;
    r->mid = (char *)p + guard + c_size - vm_head;
    r->size = total;
    r->guard = guard;
    r->c_size = c_size - vm_head;
    r->vm_size = co_cfg.vm_size + vm_head;
    /* never reserve more than half of this region's usable C stack for the
     * overflow margin: with the 64K default margin, a 64K configured stack
     * would otherwise report overflow on its very first frame */
    r->c_margin = co_cfg.c_margin;
    size_t half = r->c_size / 2;
    if (r->c_margin > half) r->c_margin = half;
    r->vg_id = -1;
    r->no_pool = 0;
    r->next = NULL;
    if (guard) region_guard(p, guard);
#ifdef KOALA_HAVE_VALGRIND
    r->vg_id = VALGRIND_STACK_REGISTER(r->lo + guard, r->hi);
#endif
    return r;
}

Region *kl_g_stack_new(void)
{
    kl_g_config();
    return region_new(co_cfg.c_size);
}

/* the main G runs the script's top-level code, which may recurse deeply in
 * the interpreter: it keeps the large KOALA_MAIN_CSTACK stack and is never
 * pooled, so the pool holds task-sized regions only
 */
Region *kl_g_stack_new_main(void)
{
    kl_g_config();
    Region *r = region_new(co_cfg.main_c_size);
    if (r) r->no_pool = 1;
    return r;
}

static void region_destroy(Region *r)
{
#ifdef KOALA_HAVE_VALGRIND
    if (r->vg_id >= 0) VALGRIND_STACK_DEREGISTER(r->vg_id);
#endif
    munmap(r->lo, r->size);
    free(r);
}

/* pooled regions: physical pages released, zero-filled on reuse */
void kl_g_stack_recycle(RegionPool *pool, Region *r)
{
    if (!r) return;
    /* the main region is one of a kind: unmap it, keep the pool uniform */
    if (r->no_pool) {
        region_destroy(r);
        return;
    }
    /* release physical pages of both stacks; they come back zero-filled,
     * and TAG_NIL == 0, so a reused VM stack is all nil */
    madvise(r->lo + r->guard, r->c_size + r->vm_size, MADV_DONTNEED);
    if (pool->count < co_cfg.pool_max) {
        r->next = pool->free;
        pool->free = r;
        pool->count++;
    } else {
        region_destroy(r);
    }
}

Region *kl_g_stack_get(RegionPool *pool)
{
    kl_g_config();
    Region *r = pool->free;
    if (r) {
        pool->free = r->next;
        pool->count--;
        r->next = NULL;
        return r;
    }
    return kl_g_stack_new();
}

void kl_g_stack_pool_fini(RegionPool *pool)
{
    while (pool->free) {
        Region *r = pool->free;
        pool->free = r->next;
        region_destroy(r);
    }
    pool->count = 0;
}

size_t kl_g_c_margin(void)
{
    kl_g_config();
    return co_cfg.c_margin;
}

#ifdef __cplusplus
}
#endif
