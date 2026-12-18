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
#include "co/co.h"
#include "list.h"
#include "log.h"
#include "safepoint.h"
#include "shadowstack.h"
#include "wsdeque.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Multi-mutator, stop-the-world, tri-color mark & sweep.
 *
 * Every block is laid out as `GCHeader + payload`; the payload pointer is
 * returned to the caller and `(GCHeader *)ptr - 1` gets the header back.
 * Small blocks are bump-allocated from the P's span cache (gcspan.h);
 * large and perm blocks carry a `GCLarge` prefix that links them into the
 * heap lists.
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

/* flags of GCHeader.flags */
#define GC_F_SMALL 1 /* a slot in an arena span; without it the block is large */
#define GC_F_ROOT  2 /* perm block traced as a root */

/* 16 bytes, keeps payload 16-byte aligned */
typedef struct _GCHeader {
    uint32_t size;
    uint8_t color;
    uint8_t kind;
    /* survived collections, perm blocks are 255 */
    uint8_t age;
    uint8_t flags;
    uint64_t reserved;
} __attribute__((aligned(16))) GCHeader;

/* large and perm blocks are calloc'ed with this 32-byte prefix */
typedef struct _GCLarge {
    List link;
    GCHeader hdr;
} GCLarge;

/* counters read racily by other threads (estimates), written atomically */
#define CNT_ADD(x, n) __atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED)
#define CNT_GET(x)    __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define CNT_SET(x, n) __atomic_store_n(&(x), (n), __ATOMIC_RELAXED)

_Static_assert(sizeof(GCHeader) == 16, "GCHeader must be 16 bytes");
_Static_assert(sizeof(GCLarge) == 32, "GCLarge must be 32 bytes");

#define GC_HEADER(ptr) ((GCHeader *)(ptr) - 1)
#define GC_LARGE(hdr)  ((GCLarge *)((char *)(hdr) - sizeof(List)))

/* max of used_size, set by KOALA_GC_MAX, e.g. 512M, 2G */
#define GC_DEFAULT_MAX_SIZE ((size_t)1 << 30)

/* first-trigger floor; the minimum grows with P, see gc_min_trigger */
#define GC_MIN_TRIGGER ((size_t)8 << 20)

/* keep at least this many bytes of empty spans mapped before madvise */
#define GC_EMPTY_KEEP_MIN ((size_t)4 << 20)

/* growth of the trigger over the live bytes, KOALA_GC_PERCENT; 100 = 2x live */
#define GC_DEFAULT_PERCENT 100
/* upper bound of KOALA_GC_PERCENT, keeps live * percent far from overflow */
#define GC_MAX_PERCENT 10000

/* every global of the collector */
typedef struct _GCHeap {
    /* phase of the running collection, GC_DONE outside a collection */
    GCState state;
    /* a collection marks and sweeps only blocks whose age is below this;
     * 255 = every non-perm block
     */
    uint8_t age_threshold;

    /* block lists, every block has a GCLarge prefix:
     *   large_list: ordinary blocks, swept when unreachable;
     *   perm_list:  permanent blocks, never swept;
     *   root_list:  permanent blocks whose _mark is called as a root
     */
    List large_list;
    List perm_list;
    List root_list;

    /* span allocator of small blocks: arenas, central lists, empty pool */
    GCSpanHeap spans;

    /* normal blocks alive after the last sweep (old included), and blocks
     * on perm_list + root_list; atomic, read racily as estimates
     */
    size_t nr_normal;
    size_t nr_perm;
    /* bytes of perm and root blocks, headers included; guarded by gc.lock */
    size_t perm_size;

    /* bytes of all blocks, headers included */
    size_t used_size;
    /* upper bound of the heap in bytes, KOALA_GC_MAX, 1G by default */
    size_t max_size;
    /* an allocation collects when the heap would exceed this many bytes;
     * reset after each collection to live * (1 + percent/100), at most max_size
     */
    size_t trigger;
    /* growth of the trigger over the live bytes, KOALA_GC_PERCENT */
    size_t percent;
    /* normal blocks allocated since the last collection, perm/root excluded;
     * freed ones are accounted by the sweep clearing this
     */
    int64_t count;

    /* gray objects waiting to be scanned, used by the GC thread only */
    WSDeque gray_dq;
    /* totals over all collections and the numbers of the last one */
    GCStats stats;
    /* callbacks on free and on collect, e.g. the gc module's debug output */
    GCHooks hooks;

    /* the GC thread: collects when there is more than one P */
    pthread_t thread;
    /* guards stats, hooks, requests, done, quit and the conds below; the
     * single-P path runs without it: the caller is the only thread
     */
    pthread_mutex_t lock;
    /* signaled when a collection is requested or quit is set */
    pthread_cond_t cond;
    /* broadcast when a collection ends, wakes gc_collect callers */
    pthread_cond_t done_cond;

    /* collection tickets, multi-P path only: requests counts gc_collect
     * calls, done is the last ticket served; one collection serves every
     * request made before it started. The single-P path never touches them,
     * so the GC thread never mistakes an inline collection for its own work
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
    .large_list = LIST_INIT(gc.large_list),
    .perm_list = LIST_INIT(gc.perm_list),
    .root_list = LIST_INIT(gc.root_list),
    .max_size = GC_DEFAULT_MAX_SIZE,
    .percent = GC_DEFAULT_PERCENT,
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

/* bytes of the heap, headers included; an estimate while mutators run */
static size_t gc_used_total(void) { return CNT_GET(gc.used_size); }

/* slow path of a small allocation: hand back the current span, settle the
 * local counters, maybe collect, then take a fresh span of the class
 */
static GCSpan *gc_refill(Processor *p, int sc)
{
    MCache *mc = &p->mc;
    if (mc->cur[sc]) {
        gc_span_put(&gc.spans, mc->cur[sc]);
        mc->cur[sc] = NULL;
    }

    /* settle the local counters into the heap */
    CNT_ADD(gc.used_size, (size_t)mc->local_bytes);
    CNT_ADD(gc.count, mc->local_count);
    mc->local_bytes = 0;
    mc->local_count = 0;

    /* collect at the trigger (settled used); the sweep returns every span,
     * cur[] included
     */
    if (CNT_GET(gc.used_size) >= gc.trigger) gc_collect();
    if (CNT_GET(gc.used_size) > gc.max_size) {
        panic("gc: out of memory, used %zu bytes exceeds max %zu bytes", CNT_GET(gc.used_size),
              gc.max_size);
    }

    GCSpan *s = gc_span_get(&gc.spans, sc, p->id);
    mc->cur[sc] = s;
    return s;
}

/* fast path: a slot of the P's current span, no lock and no atomics */
static void *gc_alloc_small(Processor *p, int sc, int size, uint8_t kind)
{
    MCache *mc = &p->mc;
    GCSpan *s = mc->cur[sc];
    if (!s) s = gc_refill(p, sc);

    void *slot = gc_span_alloc_slot(s);
    if (!slot) {
        s = gc_refill(p, sc);
        slot = gc_span_alloc_slot(s);
        ASSERT(slot);
    }

    GCHeader *hdr = slot;
    ASSERT(((uintptr_t)hdr & 15) == 0);
    hdr->size = (uint32_t)size;
    hdr->color = GC_COLOR_WHITE;
    hdr->kind = kind;
    hdr->flags = GC_F_SMALL;
    mc->local_bytes += s->slot_size;
    mc->local_count++;
    log_trace("gc: alloc %p size %d kind %d small", hdr + 1, size, kind);
    return hdr + 1;
}

static void *gc_alloc_block(int size, uint8_t kind, uint8_t age, List *list)
{
    ASSERT(gc.state == GC_DONE);
    if (size < 0) panic("gc: negative size %d", size);
    if (size == 0) size = 16;

    /* a normal small block is a slot of the P's span */
    ThreadState *ts = kl_m_current();
    if (age != 255 && size <= GC_SMALL_MAX && ts && ts->p) {
        return gc_alloc_small(ts->p, gc_size_class((size_t)size), size, kind);
    }

    /* large, perm and root blocks: a GCLarge prefix, linked under gc.lock.
     * A thread without a P lands here too; it must never allocate during a
     * collection (the GC_DONE assert above): the sweep walks large_list
     * without the lock.
     */
    size_t total = sizeof(GCLarge) + (size_t)size;
    /* unlike the small slow path (settled used >= trigger), the incoming
     * block counts here: a single large allocation may be huge on its own
     */
    if (gc_used_total() + total > gc.trigger) gc_collect();
    if (gc_used_total() + total > gc.max_size) {
        panic("gc: out of memory, used %zu + %zu bytes exceeds max %zu bytes", gc_used_total(),
              total, gc.max_size);
    }

    pthread_mutex_lock(&gc.lock);
    GCLarge *lg = calloc(1, total);
    if (!lg) {
        log_fatal("gc: calloc %zu bytes failed", total);
        abort();
    }

    /* large blocks come from libc, not the arenas, so they miss the arena's
     * MADV_HUGEPAGE: a multi-MB values array would fault once per 4KB. madvise
     * needs a page-aligned start, and calloc's payload sits past the chunk header.
     */
    if (total >= (2u << 20)) {
        uintptr_t pg = (uintptr_t)lg & ~(uintptr_t)4095;
        madvise((void *)pg, total + ((uintptr_t)lg - pg), MADV_HUGEPAGE);
    }

    GCHeader *hdr = &lg->hdr;
    ASSERT(((uintptr_t)(hdr + 1) & 15) == 0);
    hdr->size = (uint32_t)size;
    hdr->color = GC_COLOR_WHITE;
    hdr->kind = kind;
    hdr->age = age;
    if (list == &gc.root_list) hdr->flags = GC_F_ROOT;
    log_trace("gc: alloc %p size %d kind %d age %d", hdr + 1, size, kind, age);

    list_push_back(list, &lg->link);
    CNT_ADD(gc.used_size, total);
    /* perm blocks are not normal: gc.count feeds gc_normal_count */
    if (age != 255) CNT_ADD(gc.count, 1);
    if (age == 255) {
        CNT_ADD(gc.nr_perm, 1);
        gc.perm_size += total;
    }
    pthread_mutex_unlock(&gc.lock);
    return hdr + 1;
}

void *gc_alloc(int size) { return gc_alloc_block(size, GC_KIND_OBJECT, 0, &gc.large_list); }

/*
perm blocks are never marked, scanned or freed; a root one is traced by its _mark each collection
 */
void *gc_alloc_perm(int size, int root)
{
    return gc_alloc_block(size, GC_KIND_OBJECT, 255, root ? &gc.root_list : &gc.perm_list);
}

TValue *gc_alloc_values(int n)
{
    return gc_alloc_block(n * sizeof(TValue), GC_KIND_VALUES, 0, &gc.large_list);
}

void *gc_alloc_bytes(int size) { return gc_alloc_block(size, GC_KIND_BYTES, 0, &gc.large_list); }

void *gc_alloc_perm_bytes(int size)
{
    return gc_alloc_block(size, GC_KIND_BYTES, 255, &gc.perm_list);
}

TValue *gc_alloc_perm_values(int n)
{
    return gc_alloc_block(n * sizeof(TValue), GC_KIND_VALUES, 255, &gc.perm_list);
}

/* internal: no mutator frees a block, the sweep and gc_fini do;
 * gc.lock held, or every mutator stopped
 */
static void gc_free(GCHeader *hdr)
{
    log_trace("gc: free %p size %u kind %d age %d", hdr + 1, hdr->size, hdr->kind, hdr->age);
    if (hdr->kind == GC_KIND_OBJECT) {
        Object *obj = (Object *)(hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp && tp->_free) tp->_free(obj);
    }
    /* a small slot goes back to its span; the sweep recomputes the totals */
    if (hdr->flags & GC_F_SMALL) {
        hdr->color = 0; /* FREE */
#ifndef NDEBUG
        /* poison the payload past the freelist next word (its first 8 bytes);
         * the header and the next pointer must stay intact */
        GCSpan *s = gc_span_of(hdr);
        memset((char *)hdr + GC_SLOT_HDR + 8, 0xDB, s->slot_size - GC_SLOT_HDR - 8);
#endif
        gc_span_free_slot(gc_span_of(hdr), hdr);
        return;
    }

    GCLarge *lg = GC_LARGE(hdr);
    list_remove(&lg->link);
    /* used_size and count are left alone, like for small slots: the sweep
     * recomputes used_size and clears count, gc_fini zeroes them at the end
     */
    if (hdr->age == 255) {
        CNT_ADD(gc.nr_perm, -1);
        gc.perm_size -= sizeof(GCLarge) + hdr->size;
    }
    free(lg);
}

/*---------------------------------------------------------------------------+
 |   Mark                                                                    |
 +---------------------------------------------------------------------------*/

void gc_mark(void *ptr)
{
    if (!ptr) return;

    GCHeader *hdr = GC_HEADER(ptr);
    ASSERT(hdr->color != 0); /* marking a FREE slot is a dangling reference */

    if (hdr->age >= gc.age_threshold) return;
    if (hdr->color != GC_COLOR_WHITE) return;

    if (hdr->kind == GC_KIND_BYTES) {
        /* no references, nothing to scan */
        hdr->color = GC_COLOR_BLACK;
        return;
    }

    if (hdr->kind == GC_KIND_OBJECT && (OB_TYPE(ptr)->flags & TP_FLAGS_NOSCAN)) {
        /* scalar-only instance: blacken without queueing it for a scan */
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
    GCLarge *lg;
    list_foreach(lg, link, &gc.root_list) {
        Object *obj = (Object *)(&lg->hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp->_mark) tp->_mark(obj);
    }

    /* a G is an object: its _mark scans its stack */
    kl_p_mark(gc_mark);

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

/* STW: give every P's held spans back to the central lists and settle the
 * local counters; afterwards every cur[] is NULL
 */
static void gc_flush_mcaches(void)
{
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
            GCSpan *s = mc->cur[sc];
            if (s) {
                gc_span_put(&gc.spans, s);
                mc->cur[sc] = NULL;
            }
        }
        CNT_ADD(gc.used_size, (size_t)mc->local_bytes);
        CNT_ADD(gc.count, mc->local_count);
        mc->local_bytes = 0;
        mc->local_count = 0;
    }
}

/* STW: re-classify a swept span. `cur` is the list it is on now; a span that
 * stays in the same list keeps its link, so the safe walk never revisits it.
 * A sweep only frees slots, so a full span moves to partial or empty, never
 * the other way round.
 */
static void gc_span_reclass(GCSpan *s, List *cur)
{
    ASSERT(s->owner == -1);
    if (s->nfree == s->nslots) {
        list_remove(&s->link);
        s->bump = 0;
        s->freelist = NULL;
        list_push_back(&gc.spans.empty_ready, &s->link);
        gc.spans.nempty_ready++;
    } else if (s->nfree > 0) {
        List *partial = &gc.spans.central[s->sizeclass].partial;
        if (cur != partial) {
            list_remove(&s->link);
            list_push_back(partial, &s->link);
        }
    } else {
        List *full = &gc.spans.central[s->sizeclass].full;
        if (cur != full) {
            list_remove(&s->link);
            list_push_back(full, &s->link);
        }
    }
}

/* sweep the used slots of one span; FREE slots (color 0) are skipped */
static void gc_sweep_span(GCSpan *s, GCCycleStats *last)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (hdr->color == 0) continue; /* FREE */

        /* old blocks are not marked, keep them */
        if (hdr->age >= gc.age_threshold) {
            last->old++;
            last->old_size += s->slot_size;
            continue;
        }

        if (hdr->color == GC_COLOR_WHITE) {
            if (gc.hooks.on_free) gc.hooks.on_free(hdr + 1, hdr->kind, hdr->size);
            last->freed++;
            last->freed_size += s->slot_size;
            gc_free(hdr);
        } else {
            ASSERT(hdr->color == GC_COLOR_BLACK);
            hdr->color = GC_COLOR_WHITE;
            if (hdr->age < 254) hdr->age++;
            last->alive++;
            last->alive_size += s->slot_size;
        }
    }
}

static void gc_sweep(void)
{
    GCCycleStats *last = &gc.stats.last;

    /* small blocks: partial first, then full; a swept span never moves back
     * to a list already walked, so each span is visited exactly once
     */
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        GCSpan *s, *nxt;
        list_foreach_safe(s, nxt, link, &c->partial) {
            gc_sweep_span(s, last);
            gc_span_reclass(s, &c->partial);
        }
        list_foreach_safe(s, nxt, link, &c->full) {
            gc_sweep_span(s, last);
            gc_span_reclass(s, &c->full);
        }
    }

    /* large blocks */
    GCLarge *lg, *nxt;
    list_foreach_safe(lg, nxt, link, &gc.large_list) {
        GCHeader *hdr = &lg->hdr;
        size_t total = sizeof(GCLarge) + hdr->size;
        /* old blocks are not marked, keep them */
        if (hdr->age >= gc.age_threshold) {
            last->old++;
            last->old_size += total;
            continue;
        }

        if (hdr->color == GC_COLOR_WHITE) {
            if (gc.hooks.on_free) gc.hooks.on_free(hdr + 1, hdr->kind, hdr->size);
            last->freed++;
            last->freed_size += total;
            gc_free(hdr);
        } else {
            ASSERT(hdr->color == GC_COLOR_BLACK);
            hdr->color = GC_COLOR_WHITE;
            if (hdr->age < 254) hdr->age++;
            last->alive++;
            last->alive_size += total;
        }
    }

    /* recompute the totals from what survived; perm blocks never change */
    CNT_SET(gc.used_size, last->alive_size + last->old_size + gc.perm_size);
    CNT_SET(gc.nr_normal, last->alive + last->old);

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
/* the minimum trigger grows with P: each P may hold up to
 * NUM_CLASSES * SPAN_SIZE = 2MB unsettled, so a collection must not fire
 * before that is covered
 */
static size_t gc_min_trigger(void)
{
    size_t min = (size_t)kl_p_count() * ((size_t)2 << 20);
    if (min < GC_MIN_TRIGGER) min = GC_MIN_TRIGGER;
    return min;
}

/* one collection: on the GC thread with the world stopped (several P),
 * or on the calling thread which is the whole world (single P)
 */
static size_t _do_collect(void)
{
    ASSERT(gc.state == GC_DONE);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    double start = gc_now_ms();

    /* every mutator is stopped: take back their spans before marking */
    gc_flush_mcaches();
    gc_switch(GC_MARK_ROOTS);

    /* roots, scan and sweep timed separately, see issue-164 step 1 */
    double roots_ms = 0;
    double scan_ms = 0;
    double sweep_ms = 0;
    double t;

    while (gc.state != GC_DONE) {
        switch (gc.state) {
            case GC_MARK_ROOTS:
                t = gc_now_ms();
                gc_mark_roots();
                roots_ms = gc_now_ms() - t;
                gc_switch(GC_MARK);
                break;
            case GC_MARK:
                t = gc_now_ms();
                gc_scan();
                scan_ms = gc_now_ms() - t;
                gc_switch(GC_SWEEP);
                break;
            case GC_SWEEP:
                t = gc_now_ms();
                gc_sweep();
                sweep_ms = gc_now_ms() - t;
                gc_switch(GC_DONE);
                break;
            default:
                UNREACHABLE();
        }
    }

    gc.stats.last.roots_ms = roots_ms;
    gc.stats.last.scan_ms = scan_ms;
    gc.stats.last.sweep_ms = sweep_ms;

#ifndef NDEBUG
    /* the sweep returned every span, no P holds one any more */
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
    }
#endif

    gc.count = 0;

    /* trigger = max(min_trigger, live * (1 + percent/100)), min_trigger grows
     * with P; live/100 first keeps the product far from overflow
     */
    size_t min_trigger = gc_min_trigger();
    size_t live = gc.stats.last.alive_size + gc.stats.last.old_size;
    size_t next = live + live / 100 * gc.percent;
    if (next < min_trigger) next = min_trigger;
    gc.trigger = next < gc.max_size ? next : gc.max_size;

    /* give back empty spans beyond max(trigger/4, 4MB) of the NEW trigger to
     * the OS; released spans read as zero and are reused only after the ready
     * ones
     */
    size_t keep = gc.trigger / 4;
    if (keep < GC_EMPTY_KEEP_MIN) keep = GC_EMPTY_KEEP_MIN;
    gc_span_release_empty(&gc.spans, keep);
    gc.stats.last.elapsed_ms = gc_now_ms() - start;
    gc.stats.collections++;
    gc.stats.collected += gc.stats.last.freed;
    gc.stats.collected_size += gc.stats.last.freed_size;

    /* accumulate the timings over all collections */
    gc.stats.elapsed_ms += gc.stats.last.elapsed_ms;
    gc.stats.roots_ms += roots_ms;
    gc.stats.scan_ms += scan_ms;
    gc.stats.sweep_ms += sweep_ms;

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
        gc_wait_stopped(kl_p_count());
        _do_collect();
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
    /* one P: M is one per P, so the caller is the only mutator, the whole
     * world; collect on this thread, no tickets and no stop-the-world
     * handshake. The GC thread stays idle in this mode: only the multi-P
     * path below bumps gc.requests, its wake predicate. Concurrent calls
     * from threads without a P are not supported here, see gc.h
     */
    if (kl_p_count() == 1) {
        _do_collect();
        return gc.stats.last.freed;
    }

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

/* settle the calling P's local counters so a reader sees its recent small
 * allocations; other P's stay unsettled (an estimate). A rare slow path: the
 * owner writes its own mcache, the globals are atomic, the fast path stays
 * lock-free.
 */
static void gc_settle_local(void)
{
    ThreadState *ts = kl_m_current();
    if (!ts || !ts->p) return;
    MCache *mc = &ts->p->mc;
    CNT_ADD(gc.used_size, (size_t)mc->local_bytes);
    CNT_ADD(gc.count, mc->local_count);
    mc->local_bytes = 0;
    mc->local_count = 0;
}

int64_t gc_get_count(void)
{
    gc_settle_local();
    return CNT_GET(gc.count);
}

/* survivors of the last sweep (old blocks included) plus the settled new ones */
size_t gc_normal_count(void)
{
    gc_settle_local();
    return CNT_GET(gc.nr_normal) + CNT_GET(gc.count);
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

    /* trigger growth over the live bytes: 100 (default) = 2x live, like GOGC */
    gc.percent = GC_DEFAULT_PERCENT;
    const char *pct = getenv("KOALA_GC_PERCENT");
    if (pct) {
        char *end;
        errno = 0;
        unsigned long long n = strtoull(pct, &end, 10);
        if (errno || end == pct || *end || n > GC_MAX_PERCENT) {
            panic("gc: invalid KOALA_GC_PERCENT '%s'", pct);
        }
        gc.percent = (size_t)n;
    }
    log_debug("gc: percent %zu", gc.percent);

    gc.nr_normal = 0;
    gc.nr_perm = 0;
    gc.perm_size = 0;
    gc.count = 0;
    gc.used_size = 0;
    gc.trigger = gc_min_trigger();
    if (gc.trigger > gc.max_size) gc.trigger = gc.max_size;
    memset(&gc.stats, 0, sizeof(gc.stats));

    init_list(&gc.large_list);
    init_list(&gc.perm_list);
    init_list(&gc.root_list);
    gc_span_heap_init(&gc.spans);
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
    GCLarge *lg, *nxt;
    list_foreach_safe(lg, nxt, link, list) {
        gc_free(&lg->hdr);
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
    gc_flush_mcaches();

    /* release the internals of every live small slot; the arenas are unmapped
     * below, so the slots themselves need no free
     */
    GCArena *arena, *anxt;
    list_foreach_safe(arena, anxt, link, &gc.spans.arenas) {
        for (int i = 1; i < GC_SPANS_PER_ARENA; i++) {
            GCSpan *s = &arena->metas[i];
            /* the flush above returned every span */
            ASSERT(s->owner == -1);
            for (uint16_t j = 0; j < s->bump; j++) {
                GCHeader *hdr = (GCHeader *)(s->base + (size_t)j * s->slot_size);
                if (hdr->color == 0 || hdr->kind != GC_KIND_OBJECT) continue;
                Object *obj = (Object *)(hdr + 1);
                TypeObject *tp = OB_TYPE(obj);
                if (tp && tp->_free) tp->_free(obj);
            }
        }
    }

    gc_free_list(&gc.large_list);
    gc_free_list(&gc.perm_list);
    gc_free_list(&gc.root_list);
    gc_span_heap_fini(&gc.spans);
    wsdq_fini(&gc.gray_dq);

    gc.used_size = 0;
    gc.count = 0;
    gc.nr_normal = 0;
    gc.nr_perm = 0;
    gc.perm_size = 0;
}

#ifdef __cplusplus
}
#endif
