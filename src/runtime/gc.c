/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "gc.h"
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "list.h"
#include "log.h"
#include "proc.h"
#include "safepoint.h"
#include "shadowstack.h"
#include "wsdeque.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Single-threaded, stop-the-world, tri-color mark & sweep.
 *
 * Every block is laid out as `GCHeader + payload`; the payload pointer is
 * returned to the caller and `(GCHeader *)ptr - 1` gets the header back.
 */

typedef enum _GCState {
    GC_DONE,       /* idle, mutator may allocate */
    GC_MARK_ROOTS, /* push roots into the gray deque */
    GC_MARK,       /* drain the gray deque */
    GC_SWEEP,      /* free white blocks, reset black to white */
} GCState;

typedef enum _GCColor {
    GC_COLOR_WHITE = 1,
    GC_COLOR_GRAY,
    GC_COLOR_BLACK,
} GCColor;

/* keeps payload 16-byte aligned */
typedef struct _GCHeader {
    List link;
    uint32_t size;
    uint8_t color;
    uint8_t kind;
    /* survived collections, perm blocks are 255 */
    uint8_t age;
    /* P whose buffer holds the block, GC_IN_HEAP once merged */
    int16_t owner;
} __attribute__((aligned(16))) GCHeader;

#define GC_IN_HEAP (-1)

/* counters read racily by other threads (estimates), written atomically */
#define CNT_ADD(x, n) __atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED)
#define CNT_GET(x)    __atomic_load_n(&(x), __ATOMIC_RELAXED)

_Static_assert(sizeof(GCHeader) % 16 == 0, "GCHeader must be 16-byte aligned");

#define GC_HEADER(ptr) ((GCHeader *)(ptr) - 1)

/* max of used_size, set by KOALA_GC_MAX, e.g. 512M, 2G */
#define GC_DEFAULT_MAX_SIZE ((size_t)1 << 30)

/* first trigger; later twice the live size after the last collection */
#define GC_MIN_TRIGGER ((size_t)8 << 20)

/* every global of the collector */
typedef struct _GCHeap {
    /* phase of the running collection, GC_DONE outside a collection */
    GCState state;
    /* a collection marks and sweeps only blocks whose age is below this;
     * 255 = every non-perm block
     */
    uint8_t age_threshold;

    /* block lists, merged blocks only (blocks still in a P's GCLocal are not
     * here):
     *   normal_list: ordinary blocks, swept when unreachable;
     *   perm_list:   permanent blocks, never swept;
     *   root_list:   permanent blocks whose _mark is called as a root
     */
    List normal_list;
    List perm_list;
    List root_list;

    /* number of blocks on normal_list / perm_list + root_list, buffers
     * included once merged; atomic, read racily as estimates
     */
    size_t nr_normal;
    size_t nr_perm;

    /* bytes of merged blocks, headers included */
    size_t used_size;
    /* upper bound of the heap in bytes, KOALA_GC_MAX, 1G by default */
    size_t max_size;
    /* an allocation collects when the heap would exceed this many bytes;
     * reset after each collection to twice the live bytes, at most max_size
     */
    size_t trigger;
    /* blocks allocated minus blocks freed since the last collection */
    int64_t count;

    /* gray objects waiting to be scanned, used by the GC thread only */
    WSDeque gray_dq;
    /* totals over all collections and the numbers of the last one */
    GCStats stats;
    /* callbacks on free and on collect, e.g. the gc module's debug output */
    GCHooks hooks;

    /* the GC thread: the only thread that collects */
    pthread_t thread;
    /* guards stats, hooks, requests, done, quit and the conds below */
    pthread_mutex_t lock;
    /* signaled when a collection is requested or quit is set */
    pthread_cond_t cond;
    /* broadcast when a collection ends, wakes gc_collect callers */
    pthread_cond_t done_cond;

    /* collection tickets: requests counts gc_collect calls, done is the
     * last ticket served; one collection serves every request made before it
     * started
     */
    uint64_t requests;
    uint64_t done;
    /* set by gc_fini: the GC thread exits */
    int quit;

    /* 1 from gc_stop_world to gc_start_world: every mutator must stop;
     * a stopped mutator futex-waits on it until it is 0 again
     */
    _Atomic uint32_t active;
    /* mutators that do not touch the heap now: stopped at a safepoint, or
     * between kl_enter_safepoint and kl_leave_safepoint (blocked, idle or
     * exited); the GC thread waits until it reaches the number of P
     */
    _Atomic uint32_t nstopped;

    /* the SIGSEGV handler installed before ours, called for other faults */
    struct sigaction old_segv;
    /* our SIGSEGV handler is installed */
    int segv_installed;
} GCHeap;

static GCHeap gc = {
    .state = GC_DONE,
    .age_threshold = 255,
    .normal_list = LIST_INIT(gc.normal_list),
    .perm_list = LIST_INIT(gc.perm_list),
    .root_list = LIST_INIT(gc.root_list),
    .max_size = GC_DEFAULT_MAX_SIZE,
};

static const char *gc_state_names[] = {
    "DONE",
    "MARK_ROOTS",
    "MARK",
    "SWEEP",
};

static void gc_switch(GCState state)
{
    log_debug("gc: %s -> %s", gc_state_names[gc.state], gc_state_names[state]);
    gc.state = state;
}

/*---------------------------------------------------------------------------+
 |   Allocation                                                              |
 +---------------------------------------------------------------------------*/

/* merged into the heap once a P buffered this many bytes */
#define GC_LOCAL_FLUSH ((int64_t)64 << 10)

/* buffer of the current P: every allocation happens after init_threads */
static GCLocal *gc_local(void)
{
    ThreadState *ts = kl_ts();
    ASSERT(ts && ts->p);
    return &ts->p->gcl;
}

/* Merge a P buffer into the heap: gc.lock and the buffer lock held, or every
 * mutator stopped
 */
static void gc_local_merge(GCLocal *l)
{
    if (!list_empty(&l->list)) {
        GCHeader *hdr;
        list_foreach(hdr, link, &l->list) hdr->owner = GC_IN_HEAP;
        List *first = l->list.next;
        List *last = l->list.prev;
        List *tail = gc.normal_list.prev;
        tail->next = first;
        first->prev = tail;
        last->next = &gc.normal_list;
        gc.normal_list.prev = last;
        init_list(&l->list);
    }
    CNT_ADD(gc.used_size, (size_t)CNT_GET(l->used));
    CNT_ADD(gc.nr_normal, (size_t)CNT_GET(l->nblocks));
    CNT_ADD(gc.count, CNT_GET(l->count));
    __atomic_store_n(&l->used, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&l->nblocks, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&l->count, 0, __ATOMIC_RELAXED);
}

/* every mutator stopped: no lock needed */
static void gc_merge_all(void)
{
    for (int i = 0; i < kl_nprocs(); i++) gc_local_merge(&kl_proc_at(i)->gcl);
}

/* bytes of the heap and of every P buffer; an estimate while mutators run */
static size_t gc_used_total(void)
{
    int64_t n = (int64_t)CNT_GET(gc.used_size);
    for (int i = 0; i < kl_nprocs(); i++) n += CNT_GET(kl_proc_at(i)->gcl.used);
    return (size_t)n;
}

static void *gc_alloc_block(int size, uint8_t kind, uint8_t age, List *list)
{
    ASSERT(gc.state == GC_DONE);
    size_t total = sizeof(GCHeader) + size;
    GCLocal *l = gc_local();

    /* collect at the trigger */
    if (gc_used_total() + total > gc.trigger) gc_collect();
    if (gc_used_total() + total > gc.max_size) {
        panic("gc: out of memory, used %zu + %zu bytes exceeds max %zu bytes", gc_used_total(),
              total, gc.max_size);
    }

    GCHeader *hdr = calloc(1, total);
    if (!hdr) {
        log_fatal("gc: calloc %zu bytes failed", total);
        abort();
    }
    hdr->size = size;
    hdr->color = GC_COLOR_WHITE;
    hdr->kind = kind;
    hdr->age = age;
    log_trace("gc: alloc %p size %d kind %d age %d", hdr + 1, size, kind, age);

    /* normal blocks: into the buffer of the P */
    if (list == &gc.normal_list) {
        pthread_mutex_lock(&l->lock);
        hdr->owner = (int16_t)l->id;
        list_push_back(&l->list, &hdr->link);
        CNT_ADD(l->used, (int64_t)total);
        CNT_ADD(l->nblocks, 1);
        CNT_ADD(l->count, 1);
        int full = CNT_GET(l->used) >= GC_LOCAL_FLUSH;
        pthread_mutex_unlock(&l->lock);
        if (full) {
            /* lock order: heap, then buffer */
            pthread_mutex_lock(&gc.lock);
            pthread_mutex_lock(&l->lock);
            gc_local_merge(l);
            pthread_mutex_unlock(&l->lock);
            pthread_mutex_unlock(&gc.lock);
        }
        return hdr + 1;
    }

    /* perm and root blocks: straight into the heap */
    hdr->owner = GC_IN_HEAP;
    pthread_mutex_lock(&gc.lock);
    list_push_back(list, &hdr->link);
    CNT_ADD(gc.used_size, total);
    CNT_ADD(gc.count, 1);
    CNT_ADD(gc.nr_perm, 1);
    pthread_mutex_unlock(&gc.lock);
    return hdr + 1;
}

void *gc_alloc(int size) { return gc_alloc_block(size, GC_KIND_OBJECT, 0, &gc.normal_list); }

/*
perm blocks are never marked, scanned or freed; a root one is traced by its _mark each collection
 */
void *gc_alloc_perm(int size, int root)
{
    return gc_alloc_block(size, GC_KIND_OBJECT, 255, root ? &gc.root_list : &gc.perm_list);
}

TValue *gc_alloc_values(int n)
{
    return gc_alloc_block(n * sizeof(TValue), GC_KIND_VALUES, 0, &gc.normal_list);
}

void *gc_alloc_bytes(int size) { return gc_alloc_block(size, GC_KIND_BYTES, 0, &gc.normal_list); }

void *gc_alloc_perm_bytes(int size)
{
    return gc_alloc_block(size, GC_KIND_BYTES, 255, &gc.perm_list);
}

TValue *gc_alloc_perm_values(int n)
{
    return gc_alloc_block(n * sizeof(TValue), GC_KIND_VALUES, 255, &gc.perm_list);
}

/* Unlink and free a heap block: gc.lock held, or every mutator stopped */
static void gc_release_block(GCHeader *hdr)
{
    list_remove(&hdr->link);
    CNT_ADD(gc.used_size, -(sizeof(GCHeader) + hdr->size));
    CNT_ADD(gc.count, -1);
    if (hdr->age == 255) {
        CNT_ADD(gc.nr_perm, -1);
    } else {
        CNT_ADD(gc.nr_normal, -1);
    }
    free(hdr);
}

static void gc_free_block(GCHeader *hdr)
{
    log_trace("gc: free %p size %u kind %d age %d", hdr + 1, hdr->size, hdr->kind, hdr->age);
    if (hdr->kind == GC_KIND_OBJECT) {
        Object *obj = (Object *)(hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp && tp->_free) tp->_free(obj);
    }
    gc_release_block(hdr);
}

void gc_free(void *ptr)
{
    if (!ptr) return;
    GCHeader *hdr = GC_HEADER(ptr);
    ASSERT(gc.state == GC_DONE);
    ASSERT(hdr->age != 255);
    log_trace("gc: free (manual) %p size %u kind %d", ptr, hdr->size, hdr->kind);
    /* in a P buffer: under that buffer's lock, unless merged meanwhile */
    for (;;) {
        int owner = __atomic_load_n(&hdr->owner, __ATOMIC_ACQUIRE);
        if (owner == GC_IN_HEAP) break;
        GCLocal *l = &kl_proc_at(owner)->gcl;
        pthread_mutex_lock(&l->lock);
        if (hdr->owner == owner) {
            list_remove(&hdr->link);
            CNT_ADD(l->used, -(int64_t)(sizeof(GCHeader) + hdr->size));
            CNT_ADD(l->nblocks, -1);
            CNT_ADD(l->count, -1);
            pthread_mutex_unlock(&l->lock);
            free(hdr);
            return;
        }
        pthread_mutex_unlock(&l->lock);
    }

    /* in the heap */
    pthread_mutex_lock(&gc.lock);
    gc_release_block(hdr);
    pthread_mutex_unlock(&gc.lock);
}

/*---------------------------------------------------------------------------+
 |   Mark                                                                    |
 +---------------------------------------------------------------------------*/

void gc_mark(void *ptr)
{
    if (!ptr) return;

    GCHeader *hdr = GC_HEADER(ptr);

    if (hdr->age >= gc.age_threshold) return;
    if (hdr->color != GC_COLOR_WHITE) return;

    if (hdr->kind == GC_KIND_BYTES) {
        /* no references, nothing to scan */
        hdr->color = GC_COLOR_BLACK;
        return;
    }

    ASSERT(hdr->kind == GC_KIND_OBJECT || hdr->kind == GC_KIND_VALUES);
    log_trace("gc: gray %p", ptr);
    hdr->color = GC_COLOR_GRAY;
    wsdq_push(&gc.gray_dq, ptr);
}

void gc_mark_value(TValue *val)
{
    Object *obj = NULL;

    if (is_ref(val)) {
        obj = val->obj;
    } else if (is_intf(val)) {
        IntfTable *itab = (IntfTable *)val->itab;
        if (tp_is_ref_type(itab->tp)) obj = val->obj;
    }

    /* type objects are meta info: static or perm, never collected */
    if (!obj || OB_TYPE(obj) == &type_type) return;

    gc_mark(obj);
}

void gc_mark_stack(KoalaState *ks)
{
    CallFrame *cf = ks->cf;
    while (cf) {
        gc_mark(cf->code);
        gc_mark(cf->module);
        cf = cf->back;
    }

    TValue *end = ks->stack_top;
    if (ks->cf && ks->cf->code) end += ks->cf->code->cs.max_call_args;
    for (TValue *v = ks->stack_base; v < end; v++) {
        gc_mark_value(v);
    }

    /* slots hold the addresses of Object* locals of natives */
    for (ShadowStack *ss = ks->shadow; ss; ss = ss->back) {
        for (uint32_t i = 0; i < ss->count; i++) gc_mark(*(Object **)ss->slots[i]);
    }
}

static void gc_mark_roots(void)
{
    GCHeader *hdr;
    list_foreach(hdr, link, &gc.root_list) {
        Object *obj = (Object *)(hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp->_mark) tp->_mark(obj);
    }

    /* a G is an object: its _mark scans its stack */
    kl_procs_mark(gc_mark);

    log_debug("gc: mark roots, %ld gray", (long)wsdq_size(&gc.gray_dq));
}

static void gc_scan(void)
{
    void *ptr;
    while ((ptr = wsdq_pop(&gc.gray_dq))) {
        GCHeader *hdr = GC_HEADER(ptr);
        hdr->color = GC_COLOR_BLACK;
        if (hdr->kind == GC_KIND_OBJECT) {
            TypeObject *tp = OB_TYPE((Object *)ptr);
            log_trace("gc: scan %p type %s", ptr, tp->name);
            if (tp->_mark) tp->_mark(ptr);
        } else {
            ASSERT(hdr->kind == GC_KIND_VALUES);
            int n = hdr->size / sizeof(TValue);
            log_trace("gc: scan %p values %d", ptr, n);
            TValue *vals = ptr;
            for (int i = 0; i < n; i++) gc_mark_value(&vals[i]);
        }
        gc.stats.last.scanned++;
    }
    log_debug("gc: mark, %zu scanned", gc.stats.last.scanned);
}

/*---------------------------------------------------------------------------+
 |   Sweep                                                                   |
 +---------------------------------------------------------------------------*/

static void gc_sweep(void)
{
    GCCycleStats *last = &gc.stats.last;
    GCHeader *hdr, *nxt;
    list_foreach_safe(hdr, nxt, link, &gc.normal_list) {
        /* old blocks are not marked, keep them */
        if (hdr->age >= gc.age_threshold) {
            last->old++;
            continue;
        }

        size_t total = sizeof(GCHeader) + hdr->size;
        if (hdr->color == GC_COLOR_WHITE) {
            if (gc.hooks.on_free) gc.hooks.on_free(hdr + 1, hdr->kind, hdr->size);
            last->freed++;
            last->freed_size += total;
            gc_free_block(hdr);
        } else {
            ASSERT(hdr->color == GC_COLOR_BLACK);
            hdr->color = GC_COLOR_WHITE;
            if (hdr->age < 254) hdr->age++;
            last->alive++;
            last->alive_size += total;
        }
    }
    log_debug("gc: sweep, freed %zu (%zu bytes), alive %zu (%zu bytes), old %zu", last->freed,
              last->freed_size, last->alive, last->alive_size, last->old);
}

/*---------------------------------------------------------------------------+
 |   Collect                                                                 |
 +---------------------------------------------------------------------------*/

static double gc_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* One collection, on the GC thread while every mutator is stopped */
static size_t gc_do_collect(void)
{
    ASSERT(gc.state == GC_DONE);
    /* every mutator stopped: their buffers can be merged without the lock */
    gc_merge_all();
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    double start = gc_now_ms();
    gc_switch(GC_MARK_ROOTS);

    while (gc.state != GC_DONE) {
        switch (gc.state) {
            case GC_MARK_ROOTS:
                gc_mark_roots();
                gc_switch(GC_MARK);
                break;
            case GC_MARK:
                gc_scan();
                gc_switch(GC_SWEEP);
                break;
            case GC_SWEEP:
                gc_sweep();
                gc_switch(GC_DONE);
                break;
            default:
                UNREACHABLE();
        }
    }

    gc.count = 0;
    size_t next = gc.stats.last.alive_size * 2;
    if (next < GC_MIN_TRIGGER) next = GC_MIN_TRIGGER;
    gc.trigger = next < gc.max_size ? next : gc.max_size;
    gc.stats.last.elapsed_ms = gc_now_ms() - start;
    gc.stats.collections++;
    gc.stats.collected += gc.stats.last.freed;
    gc.stats.collected_size += gc.stats.last.freed_size;

    if (gc.hooks.on_collect) gc.hooks.on_collect(&gc.stats);
    return gc.stats.last.freed;
}

/*---------------------------------------------------------------------------+
 |   Safepoints                                                              |
 +---------------------------------------------------------------------------*/

uint8_t kl_poll_page[4096] __attribute__((aligned(4096)));

static void futex_wait(_Atomic uint32_t *addr, uint32_t val)
{
    syscall(SYS_futex, (void *)addr, FUTEX_WAIT_PRIVATE, val, NULL, NULL, 0);
}

static void futex_wake_all(_Atomic uint32_t *addr)
{
    syscall(SYS_futex, (void *)addr, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

static int gc_is_active(void)
{
    return atomic_load_explicit(&gc.active, memory_order_acquire) != 0;
}

void kl_enter_safepoint(void)
{
    atomic_fetch_add_explicit(&gc.nstopped, 1, memory_order_acq_rel);
    futex_wake_all(&gc.nstopped);
}

/* leave without the poll: for the fault handler, which must not fault again,
 * and for callers that poll after releasing a lock
 */
static void leave_safepoint(void)
{
    atomic_fetch_sub_explicit(&gc.nstopped, 1, memory_order_acq_rel);
}

void kl_leave_safepoint(void)
{
    /* the caller reads errno of its system call after this */
    int saved = errno;

    leave_safepoint();
    /* a GC may be running: stop here before touching the heap */
    kl_safepoint_poll();

    errno = saved;
}

/* Stop the calling thread until the GC ends; no-op when none is active */
static void safepoint_slow(void)
{
    if (!gc_is_active()) return;
    kl_enter_safepoint();
    while (gc_is_active()) futex_wait(&gc.active, 1);
    leave_safepoint();
}

/* A fault on the poll page is a safepoint; any other goes to the previous handler */
static void segv_handler(int sig, siginfo_t *info, void *ctx)
{
    uintptr_t addr = (uintptr_t)info->si_addr;
    uintptr_t page = (uintptr_t)kl_poll_page;
    if (addr >= page && addr < page + sizeof(kl_poll_page)) {
        safepoint_slow();
        return;
    }

    struct sigaction *old = &gc.old_segv;
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) {
            old->sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
        return;
    }

    /* default: fault again with the default disposition */
    signal(SIGSEGV, SIG_DFL);
}

static void safepoint_init(void)
{
    /* a forked child keeps the parent's handler */
    if (gc.segv_installed) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &gc.old_segv) != 0) panic("gc: sigaction SIGSEGV failed");
    gc.segv_installed = 1;
}

static void safepoint_fini(void)
{
    if (!gc.segv_installed) return;
    sigaction(SIGSEGV, &gc.old_segv, NULL);
    gc.segv_installed = 0;
}

static void protect_page(int prot)
{
    if (mprotect(kl_poll_page, sizeof(kl_poll_page), prot) != 0) {
        panic("gc: mprotect of the poll page failed");
    }
}

/* Stop the world: every mutator stops at its next safepoint */
static void gc_stop_world(void)
{
    atomic_store_explicit(&gc.active, 1, memory_order_release);
    protect_page(PROT_NONE);
}

/* Wait until n mutators are stopped */
static void gc_wait_stopped(int n)
{
    uint32_t cur;
    while ((cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire)) < (uint32_t)n) {
        futex_wait(&gc.nstopped, cur);
    }
}

/* Start the world again and wake the stopped mutators */
static void gc_start_world(void)
{
    protect_page(PROT_READ | PROT_WRITE);
    atomic_store_explicit(&gc.active, 0, memory_order_release);
    futex_wake_all(&gc.active);
}

/*---------------------------------------------------------------------------+
 |   GC thread                                                               |
 +---------------------------------------------------------------------------*/

static void *gc_thread_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&gc.lock);
    for (;;) {
        while (gc.done == gc.requests && !gc.quit) pthread_cond_wait(&gc.cond, &gc.lock);
        if (gc.quit) break;
        uint64_t target = gc.requests;
        pthread_mutex_unlock(&gc.lock);

        /* one mutator per P, each stops at its next safepoint */
        gc_stop_world();
        gc_wait_stopped(kl_nprocs());
        gc_do_collect();
        gc_start_world();

        pthread_mutex_lock(&gc.lock);
        gc.done = target;
        pthread_cond_broadcast(&gc.done_cond);
    }
    pthread_mutex_unlock(&gc.lock);
    return NULL;
}

size_t gc_collect(void)
{
    pthread_mutex_lock(&gc.lock);
    uint64_t ticket = ++gc.requests;
    pthread_cond_signal(&gc.cond);

    /* stopped while waiting: the GC thread counts this mutator as stopped */
    kl_enter_safepoint();
    while (gc.done < ticket) pthread_cond_wait(&gc.done_cond, &gc.lock);
    leave_safepoint();

    size_t freed = gc.stats.last.freed;
    pthread_mutex_unlock(&gc.lock);

    /* poll without gc.lock held: a GC may already be running */
    kl_safepoint_poll();
    return freed;
}

int64_t gc_get_count(void)
{
    int64_t n = CNT_GET(gc.count);
    for (int i = 0; i < kl_nprocs(); i++) n += CNT_GET(kl_proc_at(i)->gcl.count);
    return n;
}

size_t gc_normal_count(void)
{
    int64_t n = (int64_t)CNT_GET(gc.nr_normal);
    for (int i = 0; i < kl_nprocs(); i++) n += CNT_GET(kl_proc_at(i)->gcl.nblocks);
    return (size_t)n;
}

size_t gc_perm_count(void) { return CNT_GET(gc.nr_perm); }

void gc_get_stats(GCStats *stats)
{
    pthread_mutex_lock(&gc.lock);
    *stats = gc.stats;
    pthread_mutex_unlock(&gc.lock);
}

void gc_set_hooks(const GCHooks *hooks)
{
    pthread_mutex_lock(&gc.lock);
    gc.hooks = hooks ? *hooks : (GCHooks){ 0 };
    pthread_mutex_unlock(&gc.lock);
}

size_t gc_used(void) { return gc_used_total(); }

size_t gc_max(void) { return gc.max_size; }

/* bytes, or with K/M/G suffix */
static size_t gc_parse_size(const char *s)
{
    char *end;
    errno = 0;
    unsigned long long n = strtoull(s, &end, 10);
    if (errno || end == s) panic("gc: invalid KOALA_GC_MAX '%s'", s);

    int shift = 0;
    switch (toupper((unsigned char)*end)) {
        case 'K':
            shift = 10;
            end++;
            break;
        case 'M':
            shift = 20;
            end++;
            break;
        case 'G':
            shift = 30;
            end++;
            break;
        default:
            break;
    }
    if (*end || n == 0 || n > (SIZE_MAX >> shift)) panic("gc: invalid KOALA_GC_MAX '%s'", s);
    return (size_t)n << shift;
}

void gc_init(void)
{
    const char *max = getenv("KOALA_GC_MAX");
    gc.max_size = max ? gc_parse_size(max) : GC_DEFAULT_MAX_SIZE;
    log_debug("gc: max size %zu bytes", gc.max_size);

    gc.nr_normal = 0;
    gc.nr_perm = 0;
    gc.count = 0;
    gc.trigger = GC_MIN_TRIGGER < gc.max_size ? GC_MIN_TRIGGER : gc.max_size;
    memset(&gc.stats, 0, sizeof(gc.stats));

    init_list(&gc.normal_list);
    init_list(&gc.perm_list);
    init_list(&gc.root_list);
    wsdq_init(&gc.gray_dq, 1024);
    gc_switch(GC_DONE);

    /* initialized here, not statically: a forked child starts afresh */
    pthread_mutex_init(&gc.lock, NULL);
    pthread_cond_init(&gc.cond, NULL);
    pthread_cond_init(&gc.done_cond, NULL);
    gc.requests = 0;
    gc.done = 0;
    gc.quit = 0;
    safepoint_init();
    if (pthread_create(&gc.thread, NULL, gc_thread_main, NULL) != 0) {
        panic("gc: cannot start the GC thread");
    }
}

static void gc_free_list(List *list)
{
    GCHeader *hdr, *nxt;
    list_foreach_safe(hdr, nxt, link, list) {
        gc_free_block(hdr);
    }
}

void gc_stop(void)
{
    pthread_mutex_lock(&gc.lock);
    gc.quit = 1;
    pthread_cond_signal(&gc.cond);
    pthread_mutex_unlock(&gc.lock);
    pthread_join(gc.thread, NULL);
    safepoint_fini();
}

void gc_fini(void)
{
    gc_stop();

    ASSERT(gc.state == GC_DONE);
    gc_merge_all();
    gc_free_list(&gc.normal_list);
    gc_free_list(&gc.perm_list);
    gc_free_list(&gc.root_list);
    wsdq_fini(&gc.gray_dq);
}

#ifdef __cplusplus
}
#endif
