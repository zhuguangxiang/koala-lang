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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "co/co.h"
#include "gcwb.h"
#include "gcnb.h"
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

/* Collection phase, published release by the GC thread and read acquire by
 * mutators. Only GC_FULL runs today; the CMS phases are reserved for the
 * concurrent collector (docs/koala_gc_cms_v1.md). Internal to the collector:
 * other modules use the gc_alloc / gc_wb_* API, never the phase directly.
 */
typedef enum _GCState {
    GC_DONE,       /* idle, mutator may allocate */
    GC_FULL,       /* STW full collection: mark roots, mark, sweep */
    GC_MARK_ROOTS, /* CMS STW-1: mark roots */
    GC_CO_MARK,    /* CMS concurrent mark */
    GC_REMARK,     /* CMS STW-2: re-mark */
    GC_SWEEP,      /* CMS sweep */
} GCState;

/* collection mode, selected by KOALA_GC at gc_init */
typedef enum _GCMode {
    GC_MODE_FULL, /* default: the current STW mark & sweep */
    GC_MODE_CMS,  /* experimental concurrent mark (step 10B), class fields only */
} GCMode;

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

/* every global of the collector */
typedef struct _GCHeap {
    /* phase of the running collection, GC_DONE outside a collection;
     * published release by the GC thread, read acquire by mutators
     */
    _Atomic GCState state;
    /* collection mode from KOALA_GC: full (default) or cms */
    GCMode mode;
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
     * reset after each collection to twice the live bytes, at most max_size
     */
    size_t trigger;
    /* normal blocks allocated since the last collection, perm/root excluded;
     * freed ones are accounted by the sweep clearing this
     */
    int64_t count;

    /* gray objects waiting to be scanned, used by the GC thread only */
    WSDeque gray_dq;
    /* CMS write barrier: filled-buffer queue + free pool, and the monotonic
     * resource-exhaustion flag shared with the other CMS buffers (docs §2.3)
     */
    WBQueue wbq;
    _Atomic int force_full;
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

    /* Under gc.lock: the stopped-world snapshot closes a batch. A P's
     * ticket is waiting above done, completed at or below done, idle at 0. */
    uint64_t requests;
    uint64_t done;
    uint64_t cutoff;
    int pressure_pending;
    /* set by gc_fini: the GC thread exits */
    int quit;
    /* set by gc_quiesce under gc.lock: no cycle runs or starts again */
    int quiesced;

    /* 1 from gc_stop_world to gc_start_world: every mutator must stop;
     * a stopped mutator futex-waits on it until it is 0 again
     */
    _Atomic uint32_t active;
    /* The stop gate (10A.2): bit 31 GC_GATE_CLOSED, bits 0..30 the number of
     * mutators that do not touch the heap now (stopped at a safepoint, or
     * between kl_enter_safepoint and kl_leave_safepoint: blocked, idle or
     * exited). The GC closes the gate with ONE acq_rel CAS that both sees
     * every P stopped and forbids leaving; a mutator leaves only by an
     * acq_rel CAS on an open gate. Every access is an RMW or acquire load
     * on this one word, so stop and resume are totally ordered (MO) and
     * each side happens-before the other's next step.
     */
    _Atomic uint32_t nstopped;

    /* 1 once gc_ready publishes that the runtime can collect: before that,
     * allocation is allowed but never triggers GC (the scheduler's mutators
     * are not all started yet, so gc_wait_stopped could never be satisfied)
     */
    _Atomic int ready;

    /* the SIGSEGV handler installed before ours, called for other faults */
    struct sigaction old_segv;
    /* our SIGSEGV handler is installed */
    int segv_installed;
} GCHeap;

static GCHeap gc = {
    .state = GC_DONE,
    .mode = GC_MODE_FULL,
    .age_threshold = 255,
    .large_list = LIST_INIT(gc.large_list),
    .perm_list = LIST_INIT(gc.perm_list),
    .root_list = LIST_INIT(gc.root_list),
    .max_size = GC_DEFAULT_MAX_SIZE,
};

static const char *const gc_state_names[] = {
    [GC_DONE] = "DONE",       [GC_FULL] = "FULL",     [GC_MARK_ROOTS] = "MARK_ROOTS",
    [GC_CO_MARK] = "CO_MARK", [GC_REMARK] = "REMARK", [GC_SWEEP] = "SWEEP",
};

static inline GCState gc_phase(void)
{
    return atomic_load_explicit(&gc.state, memory_order_acquire);
}

/* the only legal phase transitions (docs/koala_gc_cms_v1.md §3.1); the
 * GC_REMARK -> GC_FULL edge is the CMS fallback, exercised from step 9
 */
static int gc_phase_valid(GCState from, GCState to)
{
    switch (from) {
        case GC_DONE:
            return to == GC_FULL || to == GC_MARK_ROOTS;
        case GC_FULL:
            return to == GC_DONE;
        case GC_MARK_ROOTS:
            return to == GC_CO_MARK;
        case GC_CO_MARK:
            return to == GC_REMARK;
        case GC_REMARK:
            return to == GC_SWEEP || to == GC_FULL;
        case GC_SWEEP:
            return to == GC_DONE;
    }
    return 0;
}

static void gc_switch(GCState state)
{
    GCState prev = gc_phase();
    if (!gc_phase_valid(prev, state)) {
        panic("gc: illegal phase transition %s -> %s", gc_state_names[prev], gc_state_names[state]);
    }
    log_debug("gc: %s -> %s", gc_state_names[prev], gc_state_names[state]);
    atomic_store_explicit(&gc.state, state, memory_order_release);
}

/*---------------------------------------------------------------------------+
 |   Allocation                                                              |
 +---------------------------------------------------------------------------*/

/* bytes of the heap, headers included; an estimate while mutators run */
static size_t gc_used_total(void) { return CNT_GET(gc.used_size); }

static size_t gc_collect_request(int pressure);

/* Compare used + incoming without wrapping. The exact limit is allowed. */
static int gc_exceeds(size_t used, size_t incoming, size_t limit)
{
    return used > limit || incoming > limit - used;
}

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
    size_t used = gc_used_total();
    if (atomic_load_explicit(&gc.ready, memory_order_acquire) && used >= gc.trigger) {
        gc_collect_request(used > gc.max_size);
    }
    if (CNT_GET(gc.used_size) > gc.max_size) {
        panic("gc: out of memory, used %zu bytes exceeds max %zu bytes", CNT_GET(gc.used_size),
              gc.max_size);
    }

    GCSpan *s = gc_span_get(&gc.spans, sc, p->id);
    mc->cur[sc] = s;
    return s;
}

/* Initial color of a new normal block (docs §3.4 / §3.4.1 rule 3). The phase
 * is read here, after the last point that may collect or stop, never cached
 * at allocation entry. GC_DONE: white. GC_CO_MARK: black, and OBJECT / VALUES
 * are registered in the owner P's NewBlackBuffer for the Remark force-scan;
 * BYTES hold no reference and are not registered. No safepoint may occur
 * between this call and the caller's minimal scannable initialization. */
static void gc_alloc_color(GCHeader *hdr, Processor *p)
{
    GCState st = gc_phase();
    if (st == GC_DONE) {
        hdr->color = GC_COLOR_WHITE;
        return;
    }
    ASSERT(st == GC_CO_MARK);
    ASSERT(p && p->nb);
    hdr->color = GC_COLOR_BLACK;
    if (hdr->kind != GC_KIND_BYTES) gc_nb_push(p->nb, hdr + 1, &gc.force_full);
}

/* fast path: a slot of the P's current span, no lock; one acquire load of the
 * phase (gc_alloc_color), plus one of force_full when registering new-black */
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
    hdr->kind = kind;
    hdr->flags = GC_F_SMALL;
    gc_alloc_color(hdr, p); /* after any gc_refill collection */
    mc->local_bytes += s->slot_size;
    mc->local_count++;
    log_trace("gc: alloc %p size %d kind %d small", hdr + 1, size, kind);
    return hdr + 1;
}

static void *gc_alloc_block(int size, uint8_t kind, uint8_t age, List *list)
{
    ThreadState *ts = kl_m_current();
    Processor *p = NULL;
    if (ts) p = ts->p;

    /* A thread without a P is outside the STW stop set, so no phase check can
     * make its allocation safe against a running collector (docs §3.4.1 rule
     * 4). Only while collection is not enabled is it allowed: before gc_ready
     * (the GC thread may exist but cannot collect yet) or after gc_stop (the
     * GC thread is joined). A hard check, Release too; it costs nothing on
     * the P path. */
    if (!p && atomic_load_explicit(&gc.ready, memory_order_acquire)) {
        panic("gc: allocation by a thread without a P while the collector runs");
    }
#ifndef NDEBUG
    /* entry permit: GC_DONE, or GC_CO_MARK on a P; never an STW phase. Debug
     * only, the color is decided after the slow path (gc_alloc_color). */
    GCState entry = gc_phase();
    ASSERT(entry == GC_DONE || (entry == GC_CO_MARK && p));
#endif
    if (size < 0) panic("gc: negative size %d", size);
    if (size == 0) size = 16;

    /* a normal small block is a slot of the P's span */
    if (age != 255 && size <= GC_SMALL_MAX && p) {
        return gc_alloc_small(p, gc_size_class((size_t)size), size, kind);
    }

    /* large, perm and root blocks: a GCLarge prefix, linked under gc.lock.
     * A thread without a P lands here too, only while no collector runs
     * (the gc.ready check above): the sweep walks large_list without the lock.
     */
    size_t total = sizeof(GCLarge) + (size_t)size;
    /* unlike the small slow path (settled used >= trigger), the incoming
     * block counts here: a single large allocation may be huge on its own.
     * Only a P thread may collect (docs §3.4.1 rule 5): a thread without a P
     * would be miscounted as a stopped mutator. */
    size_t used = gc_used_total();
    if (p && atomic_load_explicit(&gc.ready, memory_order_acquire) &&
        gc_exceeds(used, total, gc.trigger)) {
        gc_collect_request(gc_exceeds(used, total, gc.max_size));
    }
    if (gc_exceeds(gc_used_total(), total, gc.max_size)) {
        panic("gc: out of memory, used %zu + %zu bytes exceeds max %zu bytes", gc_used_total(),
              total, gc.max_size);
    }

    pthread_mutex_lock(&gc.lock);
    GCLarge *lg = calloc(1, total);
    if (!lg) {
        log_fatal("gc: calloc %zu bytes failed", total);
        abort();
    }
    GCHeader *hdr = &lg->hdr;
    ASSERT(((uintptr_t)(hdr + 1) & 15) == 0);
    hdr->size = (uint32_t)size;
    hdr->kind = kind;
    hdr->age = age;
    if (list == &gc.root_list) hdr->flags = GC_F_ROOT;
    /* perm / root blocks are never marked: white, unregistered, unchanged.
     * A normal block reads the phase after the possible gc_collect above. */
    if (age == 255) {
        hdr->color = GC_COLOR_WHITE;
    } else {
        gc_alloc_color(hdr, p);
    }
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

/* VERIFY mode (docs §5.1.1): GC-thread-private plain flag, set only inside
 * gc_verify_run under STW; mutators never read it. The single MARK/VERIFY
 * split sits here, so every _mark, gc_mark_value and gc_mark_stack routes
 * to the read-only walk unchanged. */
static int gc_verify_mode;
static void gc_verify_visit(void *ptr);

void gc_mark(void *ptr)
{
    if (!ptr) return;
    if (gc_verify_mode) {
        gc_verify_visit(ptr);
        return;
    }

    GCHeader *hdr = GC_HEADER(ptr);
    ASSERT(hdr->color != 0); /* marking a FREE slot is a dangling reference */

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

/* perm and root blocks are permanent (age 255), never collected or recorded */
static inline int gc_perm_block(void *ptr) { return GC_HEADER(ptr)->age == 255; }

/* The collectible object a TValue refers to, or NULL (docs §2.2): extraction
 * is shared with the shadow stack (_kl_gc_value_obj); NULL, type, perm and
 * root blocks are excluded. Shared by gc_mark_value, the write barrier and
 * VERIFY so reference identification stays consistent. */
static Object *gc_ref_obj(TValue *val)
{
    Object *obj = _kl_gc_value_obj(val);

    /* type objects are meta info: static or perm, never collected */
    if (!obj || OB_TYPE(obj) == &type_type) return NULL;
    if (gc_perm_block(obj)) return NULL;

    return obj;
}

void gc_mark_value(TValue *val)
{
    Object *obj = gc_ref_obj(val);
    if (obj) gc_mark(obj);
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

/* Scan the direct references of all permanent roots. */
static void gc_mark_root_list(void)
{
    GCLarge *lg;
    list_foreach(lg, link, &gc.root_list) {
        Object *obj = (Object *)(&lg->hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp->_mark) tp->_mark(obj);
    }
}

static void gc_mark_roots(void)
{
    gc_mark_root_list();

    /* a G is an object: its _mark scans its stack */
    kl_p_mark(gc_mark);

    log_debug("gc: mark roots, %ld gray", (long)wsdq_size(&gc.gray_dq));
}

/* Initial Mark root callback (docs §3.3): mark the G object itself AND
 * force-scan its references and stack right away -- the world resumes before
 * the gray queue is drained, so every stack must be scanned inside STW-1.
 * The G stays gray: Remark re-expands it to cover Task lifecycle changes. */
static void gc_mark_g_root(void *ptr)
{
    gc_mark(ptr);
    TypeObject *tp = OB_TYPE((Object *)ptr);
    if (tp->_mark) tp->_mark(ptr);
}

/* CMS STW-1: permanent roots plus every alive G's fields and stack; the gray
 * queue is NOT expanded here (that is Remark's job, docs §3.3). Called by
 * gc_cms_begin inside STW-1. */
static void gc_initial_mark(void)
{
    ASSERT(gc_phase() == GC_MARK_ROOTS);
    gc_mark_root_list();
    kl_p_mark(gc_mark_g_root);
    log_debug("gc: initial mark, %ld gray", (long)wsdq_size(&gc.gray_dq));
}

/* Mark the valid records of one consumed WBBuffer (docs §2.3): white targets
 * gray into gray_dq, BYTES blacken immediately; nothing is expanded here.
 * The buffer is owned by the caller, no WBQueue lock is held. */
static void gc_mark_wb_buffer(WBBuffer *b)
{
    for (uint32_t i = 0; i < b->count; i++) gc_mark(b->entries[i]);
}

#ifndef GC_TEST_CONSUMED_HOOK
#define GC_TEST_CONSUMED_HOOK(b) ((void)(b))
#endif

/* CO_MARK: consume ONE filled buffer and recycle it; report whether work was
 * taken. One buffer per call keeps termination and force_full checks in the
 * gc_co_mark loop below. */
static int gc_consume_filled(void)
{
    WBBuffer *b = gc_wb_take_filled(&gc.wbq);
    if (!b) return 0;
    gc_mark_wb_buffer(b);
    GC_TEST_CONSUMED_HOOK(b); /* records marked, buffer not yet recycled */
    gc_wb_return(&gc.wbq, b);
    return 1;
}

/* CO_MARK loop (docs §3.1): v1's concurrent-scan whitelist is empty, so the
 * only concurrently-expandable work is filled WBBuffer consumption; deferred
 * gray objects in gray_dq do NOT block termination (they wait for Remark).
 * force_full ends the loop early without draining; the full STW fallback is
 * taken at STW-2. No phase switch and no force_full reset here. Runs on the
 * GC thread between STW-1 and STW-2 of gc_cms_collect, concurrently with the
 * mutators. */
static void gc_co_mark(void)
{
    ASSERT(gc_phase() == GC_CO_MARK);
    for (;;) {
        if (atomic_load_explicit(&gc.force_full, memory_order_acquire)) return;
        if (!gc_consume_filled()) return;
    }
}

/* Remark STW-2 helper: consume every P's partial records in place, then reset
 * the count; the buffer STAYS with its P for the next cycle (gc_wb_reset
 * contract). The world is stopped, no owner can be appending. Called by
 * gc_remark below. */
static void gc_consume_local_wbs(void)
{
    ASSERT(gc_phase() == GC_REMARK);
    for (int i = 0; i < kl_p_count(); i++) {
        WBBuffer *b = kl_p_at(i)->wb;
        if (!b) continue;
        gc_mark_wb_buffer(b);
        gc_wb_reset(b);
    }
}

/* Blacken one OBJECT / VALUES block and expand its direct references (white
 * children turn gray onto gray_dq). Shared by the gray-queue drain and the
 * Remark new-black force-scan, which passes blocks that are already BLACK. */
static void gc_scan_one(void *ptr)
{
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

static void gc_scan(void)
{
    void *ptr;
    while ((ptr = wsdq_pop(&gc.gray_dq))) gc_scan_one(ptr);
    log_debug("gc: mark, %zu scanned", gc.stats.last.scanned);
}

/* Remark STW-2 (docs §3.4): collect every P's NewBlackBuffer as the
 * new_black_queue and FORCE-scan each record. A new-black block never went
 * white->gray, so the non-white skip in gc_mark would never expand it; its
 * children are discovered here and drained by the following gc_scan. The
 * chunks are freed, each P keeps its (now empty) buffer struct. A record must
 * be a black, scannable OBJECT / VALUES block: anything else means the
 * allocation/publish protocol was broken (§3.4.1 rule 2), assert, never skip. */
static void gc_scan_new_black(void)
{
    ASSERT(gc_phase() == GC_REMARK);
    for (int i = 0; i < kl_p_count(); i++) {
        NewBlackBuffer *nb = kl_p_at(i)->nb;
        if (!nb) continue;
        NBChunk *head = gc_nb_take(nb);
        for (NBChunk *c = head; c; c = c->next) {
            for (uint32_t j = 0; j < c->count; j++) {
                void *ptr = c->entries[j];
#ifndef NDEBUG
                GCHeader *hdr = GC_HEADER(ptr);
                ASSERT(hdr->color == GC_COLOR_BLACK);
                ASSERT(hdr->kind == GC_KIND_OBJECT || hdr->kind == GC_KIND_VALUES);
                ASSERT(hdr->kind != GC_KIND_OBJECT || OB_TYPE((Object *)ptr));
#endif
                gc_scan_one(ptr);
            }
        }
        gc_nb_free_chunks(head);
    }
}

/* Remark STW-2 (docs §3.1/§3.3): the world is stopped and the barrier is off
 * (phase != GC_CO_MARK). Collect every remaining filled WBBuffer and every
 * P-local partial record, then FORCE re-scan the permanent roots and every
 * alive G's Task fields + stack -- gc_mark_root_list / gc_mark_g_root bypass
 * the non-white skip, because stacks have no barrier and the insertion
 * barrier does not record deletions (docs §3.3). Finally drain gray_dq to a
 * fixpoint (deferred gray objects, incl. mutable VALUES). Between the re-scan
 * and the drain, every P's NewBlackBuffer is collected and force-scanned
 * (gc_scan_new_black, docs §3.4). force_full must be false here: an exhausted
 * cycle takes the fallback (gc_abandon_mark) instead. No phase switch and no
 * sweep. Called by gc_cms_finish_mark inside STW-2. */
static void gc_remark(void)
{
    ASSERT(gc_phase() == GC_REMARK);
    ASSERT(!atomic_load_explicit(&gc.force_full, memory_order_acquire));

    /* drain any filled buffers left by CO_MARK, then every P's partials */
    while (gc_consume_filled()) {}
    gc_consume_local_wbs();

    /* force re-scan: permanent roots and every alive G's fields + stack */
    gc_mark_root_list();
    kl_p_mark(gc_mark_g_root);

    /* force-scan every new-black block registered during GC_CO_MARK */
    gc_scan_new_black();

    /* drain the deferred gray objects to a fixpoint */
    gc_scan();
    ASSERT(wsdq_size(&gc.gray_dq) == 0);
}

/* force_full fallback step 1 (docs §3.1): abandon the concurrent mark result.
 * Recycle every pending filled buffer WITHOUT consuming its records, clear
 * every P's partial records in place (the buffer stays with its P), free every
 * P's NewBlackBuffer chunks WITHOUT force-scanning them (the full re-mark
 * rediscovers every live block from the roots), and drop the deferred gray
 * queue without expanding any object. force_full stays set (monotonic within
 * the cycle); the GC thread clears it only at cycle-end. Called by
 * gc_cms_finish_mark on the fallback path inside STW-2. */
static void gc_abandon_mark(void)
{
    ASSERT(gc_phase() == GC_REMARK);
    ASSERT(atomic_load_explicit(&gc.force_full, memory_order_acquire));

    WBBuffer *b;
    while ((b = gc_wb_take_filled(&gc.wbq))) gc_wb_return(&gc.wbq, b);
    for (int i = 0; i < kl_p_count(); i++) {
        WBBuffer *lb = kl_p_at(i)->wb;
        if (lb) gc_wb_reset(lb);
        /* new-black records are dropped unscanned: the full re-mark
         * rediscovers every live block from the roots */
        NewBlackBuffer *nb = kl_p_at(i)->nb;
        if (nb) gc_nb_fini(nb);
    }
    while (wsdq_pop(&gc.gray_dq)) {}
}

/* reset the used slots of one span to WHITE; FREE (color 0) and never-used
 * slots (i >= bump) are skipped -- the same boundary as gc_sweep_span */
static void gc_reset_span_colors(GCSpan *s)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (hdr->color == GC_COLOR_GRAY || hdr->color == GC_COLOR_BLACK)
            hdr->color = GC_COLOR_WHITE;
    }
}

/* force_full fallback step 2 (docs §3.1): reset ordinary arena spans AND
 * gc.large_list large objects to WHITE so the full STW re-mark re-decides
 * reachability from scratch (concurrent black allocations included). perm /
 * root blocks are not on these lists and are never reset. No age / allocation
 * state / reference is touched. Called on the fallback path in STW-2. */
static void gc_reset_mark_colors(void)
{
    ASSERT(gc_phase() == GC_REMARK);
    ASSERT(atomic_load_explicit(&gc.force_full, memory_order_acquire));
    ASSERT(wsdq_size(&gc.gray_dq) == 0); /* gc_abandon_mark must run first */
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        GCSpan *s;
        list_foreach(s, link, &c->partial) gc_reset_span_colors(s);
        list_foreach(s, link, &c->full) gc_reset_span_colors(s);
    }
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) {
        GCHeader *hdr = &lg->hdr;
        if (hdr->color == GC_COLOR_GRAY || hdr->color == GC_COLOR_BLACK)
            hdr->color = GC_COLOR_WHITE;
    }
}


/*---------------------------------------------------------------------------+
 |   Write barrier (CMS v1, docs/koala_gc_cms_v1.md §2)                        |
 +---------------------------------------------------------------------------*/

/* The barrier records only during concurrent mark; in GC_FULL it is off and
 * gc_wb_* degrade to plain stores. Derived from the phase, no extra switch. */
static inline int gc_wb_enabled(void) { return gc_phase() == GC_CO_MARK; }

/* Record one newly stored reference into the current P's WBBuffer (docs
 * §2.3). Only reached while concurrent marking is active; in GC_FULL the
 * barrier is off and this is never called.
 */
static void gc_wb_record(void *ptr)
{
    Processor *p = kl_p_current();
    gc_wb_push(&gc.wbq, &p->wb, ptr, &gc.force_full);
}

/* the collectible block a raw pointer refers to: skip NULL and perm/root */
static void *gc_ref_ptr(void *ptr)
{
    if (!ptr || gc_perm_block(ptr)) return NULL;
    return ptr;
}

/* record the references in a destination range AFTER the store */
static void gc_wb_record_range(TValue *vals, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        Object *obj = gc_ref_obj(&vals[i]);
        if (obj) gc_wb_record(obj);
    }
}

void gc_wb_store(TValue *slot, TValue val)
{
    *slot = val;
    if (gc_wb_enabled()) {
        Object *obj = gc_ref_obj(&val);
        if (obj) gc_wb_record(obj);
    }
}

void gc_wb_copy(TValue *dst, const TValue *src, size_t n)
{
    if (n == 0) return;
    /* memcpy contract: source and destination must not overlap */
    ASSERT((uintptr_t)(dst + n) <= (uintptr_t)src || (uintptr_t)(src + n) <= (uintptr_t)dst);
    memcpy(dst, src, n * sizeof(TValue));
    if (gc_wb_enabled()) gc_wb_record_range(dst, n);
}

void gc_wb_move(TValue *dst, const TValue *src, size_t n)
{
    if (n == 0) return;
    memmove(dst, src, n * sizeof(TValue));
    if (gc_wb_enabled()) gc_wb_record_range(dst, n);
}

void gc_wb_store_ptr(void **slot, void *val)
{
    *slot = val;
    if (gc_wb_enabled()) {
        void *ptr = gc_ref_ptr(val);
        if (ptr) gc_wb_record(ptr);
    }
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

/* Before Sweep every P must have returned its current spans to the central
 * lists: gc_sweep only walks the central lists, so a span still held in a P's
 * mc.cur[] would be missed. Required on both the FULL and the CMS STW-2 paths
 * (docs/koala_gc_cms_v1.md §3.1). */
static void gc_assert_mcaches_empty(void)
{
#ifndef NDEBUG
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
    }
#endif
}

static void gc_sweep(void)
{
    gc_assert_mcaches_empty();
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

/* The FULL mark closure: seed roots and drain to a fixpoint, both under
 * GC_FULL. Shared by the FULL cycle and the CMS force_full fallback re-mark
 * (docs/koala_gc_cms_v1.md §3.1 step 5). */
static void gc_full_mark(void)
{
    ASSERT(gc_phase() == GC_FULL);
    gc_mark_roots();
    gc_scan();
}

/* Unified allocator/stats finalize (docs §3.1 收尾②), run exactly once per
 * cycle after Sweep, shared by FULL, normal CMS and the fallback. Recomputes
 * the trigger from the survivors, returns surplus empty spans to the OS,
 * settles the cumulative stats and fires on_collect. Does NOT publish
 * GC_DONE or reset force_full: the caller owns phase publishing and the
 * CMS-specific cleanup so the ordering stays explicit. */
static void gc_finalize_cycle(double start)
{
    ASSERT(gc_phase() == GC_FULL || gc_phase() == GC_SWEEP);
    gc.count = 0;

    /* trigger = max(min_trigger, 2 * (alive + old)), min_trigger grows with P */
    size_t min_trigger = gc_min_trigger();
    size_t next = (gc.stats.last.alive_size + gc.stats.last.old_size) * 2;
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

    if (gc.hooks.on_collect) gc.hooks.on_collect(&gc.stats);
}

/* Cycle init shared by FULL and CMS: only from GC_DONE, clear the per-cycle
 * stats and stamp the start time (returned for the finalize elapsed_ms). */
static double gc_begin_cycle(void)
{
    ASSERT(gc_phase() == GC_DONE);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    return gc_now_ms();
}

/* Caller holds gc.lock. Only the owner can consume a completed result, so
 * a delayed waiter can sleep through another cycle without losing it. */
static uint64_t gc_register_request(Processor *p, int pressure)
{
    if (p->gc_request.ticket) panic("gc: overlapping requests on one P");
    if (pressure) {
        gc.pressure_pending = 1;
        if (gc_phase() == GC_CO_MARK)
            atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    }
    p->gc_request.ticket = ++gc.requests;
    return p->gc_request.ticket;
}

/* Stop set is complete and every MCache has been settled. Consume only this
 * batch's pressure; a request after the snapshot belongs to the next one. */
static int gc_close_batch(void)
{
    pthread_mutex_lock(&gc.lock);
    gc.cutoff = gc.requests;
    int pressure = gc.pressure_pending;
    gc.pressure_pending = 0;
    pthread_mutex_unlock(&gc.lock);
    return pressure || gc_used_total() > gc.max_size;
}

/* Seal the results before GC_DONE. A completed but unconsumed slot from
 * an older batch is outside (done, cutoff] and must remain untouched. */
static void gc_finish_batch(void)
{
    pthread_mutex_lock(&gc.lock);
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        uint64_t ticket = p->gc_request.ticket;
        if (ticket > gc.done && ticket <= gc.cutoff) p->gc_request.freed = gc.stats.last.freed;
    }
    pthread_mutex_unlock(&gc.lock);
    gc_switch(GC_DONE);
}

/* Publish under gc.lock after restarting the world, never resampling requests. */
static void gc_publish_batch(void)
{
    gc.done = gc.cutoff;
    pthread_cond_broadcast(&gc.done_cond);
}

/* Caller holds gc.lock and has observed completion. */
static size_t gc_consume_result(Processor *p)
{
    ASSERT(p->gc_request.ticket && p->gc_request.ticket <= gc.done);
    size_t freed = p->gc_request.freed;
    p->gc_request.ticket = 0;
    p->gc_request.freed = 0;
    return freed;
}

static void gc_do_collect(void)
{
    double start = gc_begin_cycle();

    /* every mutator is stopped: take back their spans before marking */
    gc_flush_mcaches();
    gc_close_batch(); /* already FULL, no escalation needed */
    gc_switch(GC_FULL);

    /* the whole STW cycle runs under GC_FULL */
    gc_full_mark();
    gc_sweep();

    gc_finalize_cycle(start);

    /* publish GC_DONE after the stats and trigger settle, before the world
     * resumes (gc_start_world runs after this returns): a mutator never
     * observes a STW phase (docs/koala_gc_cms_v1.md §3.1)
     */
    gc_finish_batch();
}

/*---------------------------------------------------------------------------+
 |   VERIFY: independent STW mark verification (docs §5.1)                   |
 +---------------------------------------------------------------------------*/

/* Mandatory for every CMS cycle, normal and fallback, in every build (no
 * switch). Re-walks the reachable graph from the roots with its OWN visited
 * set, LIFO work queue and parent chain: dedup never depends on a color,
 * colors are only read, gray_dq and the barrier / new-black buffers are never
 * touched. Plain malloc, never gc_alloc (it runs inside STW); exhaustion
 * panics, VERIFY is never skipped and never repairs. */

#define GC_VERIFY_STATS_DEFINED
typedef struct _GCVerifyStats {
    size_t reachable; /* distinct blocks reached from the roots */
    size_t floating;  /* black but unreachable: allowed, kept */
} GCVerifyStats;

typedef struct _VEntry {
    void *ptr;    /* NULL = empty slot */
    void *parent; /* referrer that first reached ptr, NULL for a root */
} VEntry;

typedef struct _GCVerify {
    VEntry *tab;
    size_t cap; /* power of two */
    size_t used;
    void **queue;
    size_t qcap;
    size_t qhead;
} GCVerify;

static GCVerify *gc_vstate;
static void *gc_vparent;

static void *vxmalloc(size_t n)
{
    void *p = malloc(n);
    if (!p) panic("gc verify: out of memory (%zu bytes)", n);
    return p;
}

static void *vxrealloc(void *p, size_t n)
{
    void *q = realloc(p, n);
    if (!q) panic("gc verify: out of memory (%zu bytes)", n);
    return q;
}

static size_t vhash(void *ptr)
{
    uintptr_t x = (uintptr_t)ptr;
    x ^= x >> 33;
    x *= (uintptr_t)0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= (uintptr_t)0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static GCVerify *gc_verify_new(void)
{
    GCVerify *v = vxmalloc(sizeof(*v));
    v->cap = 1024;
    v->tab = vxmalloc(v->cap * sizeof(VEntry));
    memset(v->tab, 0, v->cap * sizeof(VEntry));
    v->used = 0;
    v->qcap = 1024;
    v->queue = vxmalloc(v->qcap * sizeof(void *));
    v->qhead = 0;
    return v;
}

static void gc_verify_free(GCVerify *v)
{
    free(v->tab);
    free(v->queue);
    free(v);
}

static VEntry *vslot(GCVerify *v, void *ptr)
{
    size_t mask = v->cap - 1;
    size_t i = vhash(ptr) & mask;
    while (v->tab[i].ptr && v->tab[i].ptr != ptr) i = (i + 1) & mask;
    return &v->tab[i];
}

static void vgrow(GCVerify *v)
{
    size_t ncap = v->cap * 2;
    VEntry *nt = vxmalloc(ncap * sizeof(VEntry));
    memset(nt, 0, ncap * sizeof(VEntry));
    size_t mask = ncap - 1;
    for (size_t i = 0; i < v->cap; i++) {
        if (!v->tab[i].ptr) continue;
        size_t j = vhash(v->tab[i].ptr) & mask;
        while (nt[j].ptr) j = (j + 1) & mask;
        nt[j] = v->tab[i];
    }
    free(v->tab);
    v->tab = nt;
    v->cap = ncap;
}

static void gc_verify_add(GCVerify *v, void *ptr, void *parent)
{
    if ((v->used + 1) * 10 >= v->cap * 7) vgrow(v);
    VEntry *e = vslot(v, ptr);
    if (e->ptr) return;
    e->ptr = ptr;
    e->parent = parent;
    v->used++;
}

static int gc_verify_seen(GCVerify *v, void *ptr) { return vslot(v, ptr)->ptr != NULL; }

static void gc_verify_push(GCVerify *v, void *ptr)
{
    if (v->qhead == v->qcap) {
        v->qcap *= 2;
        v->queue = vxrealloc(v->queue, v->qcap * sizeof(void *));
    }
    v->queue[v->qhead++] = ptr;
}

static void *gc_verify_pop(GCVerify *v)
{
    if (v->qhead == 0) return NULL;
    return v->queue[--v->qhead];
}

/* print the failing block and its reference chain back to a root, panic */
static void gc_verify_fail(void *ptr, const char *why)
{
    GCHeader *hdr = GC_HEADER(ptr);
    fprintf(stderr, "gc verify: %s\n  block %p", why, ptr);
    if (hdr->kind == GC_KIND_OBJECT) fprintf(stderr, " type %s", OB_TYPE((Object *)ptr)->name);
    fprintf(stderr, "\n");
    void *p = gc_vparent;
    if (gc_verify_seen(gc_vstate, ptr)) p = vslot(gc_vstate, ptr)->parent;
    for (int d = 0; p && d < 64; d++) {
        GCHeader *ph = GC_HEADER(p);
        fprintf(stderr, "  referenced by %p", p);
        if (ph->kind == GC_KIND_OBJECT) fprintf(stderr, " type %s", OB_TYPE((Object *)p)->name);
        fprintf(stderr, "\n");
        p = vslot(gc_vstate, p)->parent;
    }
    if (!p) fprintf(stderr, "  (root)\n");
    panic("gc: VERIFY failed: %s", why);
}

/* the VERIFY branch of gc_mark: bypasses the age / color filters and the
 * BYTES blackening; perm keeps the production no-scan semantics */
static void gc_verify_visit(void *ptr)
{
    if (gc_verify_seen(gc_vstate, ptr)) return;
    GCHeader *hdr = GC_HEADER(ptr);
    if (hdr->color == 0) panic("gc: dangling reference to FREE slot %p", ptr);
    if (hdr->age == 255) return;
    if (hdr->color == GC_COLOR_WHITE) gc_verify_fail(ptr, "reachable white block (missed mark)");
    gc_verify_add(gc_vstate, ptr, gc_vparent);
    if (hdr->kind != GC_KIND_BYTES) gc_verify_push(gc_vstate, ptr);
}

/* expand one block: OBJECT through its _mark (routed by the split), VALUES
 * over the whole GC block with the shared extraction; writes no color */
static void gc_verify_scan_one(void *ptr)
{
    GCHeader *hdr = GC_HEADER(ptr);
    if (hdr->kind == GC_KIND_OBJECT) {
        TypeObject *tp = OB_TYPE((Object *)ptr);
        if (tp->_mark) tp->_mark(ptr);
    } else {
        ASSERT(hdr->kind == GC_KIND_VALUES);
        int n = hdr->size / sizeof(TValue);
        TValue *vals = ptr;
        for (int i = 0; i < n; i++) gc_mark_value(&vals[i]);
    }
}

/* whole-heap audit (docs §5.1.3), read-only */
static void gc_verify_audit_block(void *ptr, GCHeader *hdr, GCVerifyStats *st)
{
    if (hdr->color == 0) return;        /* FREE slot */
    if (hdr->age == 255) return;        /* perm */
    if (hdr->flags & GC_F_ROOT) return; /* root block */
    if (hdr->color == GC_COLOR_GRAY) gc_verify_fail(ptr, "gray residue (closure incomplete)");
    int seen = gc_verify_seen(gc_vstate, ptr);
    if (hdr->color == GC_COLOR_WHITE && seen) gc_verify_fail(ptr, "reachable white block (missed mark)");
    if (hdr->color == GC_COLOR_BLACK && !seen) st->floating++;
}

static void gc_verify_audit_span(GCSpan *s, GCVerifyStats *st)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        gc_verify_audit_block(hdr + 1, hdr, st);
    }
}

static void gc_verify_audit(GCVerifyStats *st)
{
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
    }
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        GCSpan *s;
        list_foreach(s, link, &c->partial) gc_verify_audit_span(s, st);
        list_foreach(s, link, &c->full) gc_verify_audit_span(s, st);
    }
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) gc_verify_audit_block(&lg->hdr + 1, &lg->hdr, st);
}

/* The VERIFY pass. STW only, between the mark closure and the sweep. Panics
 * on a reachable white block, any gray residue, a FREE reference or
 * resource exhaustion; never sweeps, never writes a color or a CMS queue. */
static void gc_verify_run(GCVerifyStats *stats)
{
    ASSERT(!gc_verify_mode); /* not reentrant */
    gc_flush_mcaches();      /* no-op after STW-2's flush; never a color */

    gc_vstate = gc_verify_new();
    gc_vparent = NULL;
    gc_verify_mode = 1;

    gc_mark_root_list(); /* root blocks force-scanned by their _mark */
    kl_p_mark(gc_mark);  /* every G enters as a root (parent NULL) */
    void *ptr;
    while ((ptr = gc_verify_pop(gc_vstate))) {
        gc_vparent = ptr;
        gc_verify_scan_one(ptr);
    }
    gc_vparent = NULL;

    GCVerifyStats st = { 0 };
    st.reachable = gc_vstate->used;
    gc_verify_audit(&st);

    gc_verify_mode = 0;
    gc_verify_free(gc_vstate);
    gc_vstate = NULL;
    if (stats) *stats = st;
}

/*
 * CMS cycle orchestration (docs §3.1, step 10B: real concurrent mark).
 * Three stages around the concurrent window, reusing the FULL building blocks:
 *   gc_cms_begin       STW-1: cycle init, flush, Initial Mark, -> GC_CO_MARK
 *   (GC_CO_MARK)       mutators allocate black / record barriers; gc_co_mark
 *   gc_cms_finish_mark STW-2: flush again, FINAL force_full check, then the
 *                      normal Remark (-> GC_SWEEP) or the full fallback
 *                      (abandon, reset colors, -> GC_FULL, full re-mark)
 *   gc_cms_finish      shared tail: one sweep, one finalize, clean asserts,
 *                      clear force_full, THEN publish GC_DONE
 * VERIFY (mandatory, no switch) runs between gc_cms_finish_mark and
 * gc_cms_finish, on the re-marked result in the fallback, never on the
 * abandoned one. gc_cms_collect drives the stages from the GC thread when
 * KOALA_GC=cms.
 */
static double gc_cms_begin(void)
{
    double start = gc_begin_cycle();
    gc_flush_mcaches();
    gc_switch(GC_MARK_ROOTS);
    gc_initial_mark();
    pthread_mutex_lock(&gc.lock);
    if (gc.pressure_pending) atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    gc_switch(GC_CO_MARK);
    pthread_mutex_unlock(&gc.lock);
    return start;
}

/* test-only, record only (never blocks, gc.lock not held): stage 0 right
 * after the fallback decision (mc.cur[] already flushed, before VERIFY or any
 * reset), stage 1 after the full re-mark, before the sweep */
#ifndef GC_TEST_FALLBACK_HOOK
#define GC_TEST_FALLBACK_HOOK(stage) ((void)(stage))
#endif

/* STW-2 common prefix + path choice; returns 1 when the fallback ran. The
 * concurrent loop's force_full check is only an early exit: the flag is
 * re-read here, after every mutator stopped (a last barrier write may have
 * set it), and decides the path. */
static int gc_cms_finish_mark(void)
{
    gc_switch(GC_REMARK);
    /* mutators took new spans during GC_CO_MARK; the sweep walks only the
     * central lists, so every mc.cur[] must be returned again */
    gc_flush_mcaches();
    int pressure = gc_close_batch();
    if (pressure) atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    if (atomic_load_explicit(&gc.force_full, memory_order_acquire)) {
        if (pressure) gc.stats.pressure_fallbacks++;
        else gc.stats.buffer_fallbacks++;
        GC_TEST_FALLBACK_HOOK(0); /* decided, caches flushed, nothing reset */
        gc_abandon_mark();
        gc_reset_mark_colors();
        gc_switch(GC_FULL);
        gc_full_mark();
        GC_TEST_FALLBACK_HOOK(1); /* full re-mark done, sweep not started */
        return 1;
    }
    gc_remark();
    gc_switch(GC_SWEEP);
    return 0;
}

/* cycle-end invariants before GC_DONE (docs §3.1 收尾③④): the barrier is off
 * and every temporary queue and P-local buffer is empty */
static void gc_assert_cms_clean(void)
{
#ifndef NDEBUG
    ASSERT(!gc_wb_enabled());
    ASSERT(wsdq_size(&gc.gray_dq) == 0);
    ASSERT(gc.wbq.filled_head == NULL && gc.wbq.filled_tail == NULL);
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        ASSERT(!p->wb || p->wb->count == 0);
        ASSERT(!p->nb || (!p->nb->head && !p->nb->tail));
    }
#endif
}

/* the shared tail of the normal and the fallback path: exactly one sweep and
 * one allocator/stats finalize, then reset force_full so the next cycle
 * starts clean, and only then publish GC_DONE */
static size_t gc_cms_finish(double start)
{
    ASSERT(gc_phase() == GC_SWEEP || gc_phase() == GC_FULL);
    gc_sweep();
    gc_finalize_cycle(start);
    gc_assert_cms_clean();
    atomic_store_explicit(&gc.force_full, 0, memory_order_release);
    gc_finish_batch();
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

#define GC_GATE_CLOSED ((uint32_t)1 << 31)
#define GC_GATE_COUNT  (GC_GATE_CLOSED - 1)

/* Test-only observation points (10A.2-B), empty in every production build.
 * A white-box test that includes gc.c may define them before the include to
 * learn that a thread reached a wait branch. They must stay relaxed / free
 * of synchronization, so a test can never borrow the HB under test. */
#ifndef GC_TEST_LEAVE_WAIT_HOOK
#define GC_TEST_LEAVE_WAIT_HOOK() ((void)0)
#endif
#ifndef GC_TEST_CLOSE_WAIT_HOOK
#define GC_TEST_CLOSE_WAIT_HOOK() ((void)0)
#endif
#ifndef GC_TEST_TICKET_UNLOCKED_HOOK
#define GC_TEST_TICKET_UNLOCKED_HOOK() ((void)0)
#endif
#ifndef GC_TEST_CLOSED_HOOK
#define GC_TEST_CLOSED_HOOK() ((void)0)
#endif
#ifndef GC_TEST_COMARK_HOOK
#define GC_TEST_COMARK_HOOK() ((void)0)
#endif
#ifndef GC_TEST_STW2_HOOK
#define GC_TEST_STW2_HOOK() ((void)0)
#endif
#ifndef GC_TEST_PRECONSUME_HOOK
#define GC_TEST_PRECONSUME_HOOK() ((void)0)
#endif
#ifndef GC_TEST_PUBLISH_HOOK
#define GC_TEST_PUBLISH_HOOK() ((void)0)
#endif
#ifndef GC_TEST_PUBLISHED_HOOK
#define GC_TEST_PUBLISHED_HOOK() ((void)0)
#endif
#ifndef GC_TEST_REQUEST_READY_HOOK
#define GC_TEST_REQUEST_READY_HOOK() ((void)0)
#endif
#ifndef GC_TEST_REJECT_HOOK
#define GC_TEST_REJECT_HOOK() ((void)0)
#endif

/* The gate, the active flag and the phase are touched from the SIGSEGV
 * handler: a C11 atomic that is not lock-free may take an internal lock the
 * interrupted thread already holds. Require lock-free at compile time for
 * the int-sized types, and check the actual objects in gc_init. futex needs
 * a 32-bit word. */
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "gc: int atomics must be lock-free");
_Static_assert(sizeof(uint32_t) == sizeof(unsigned int), "gc: futex word is an unsigned int");
_Static_assert(sizeof(_Atomic uint32_t) == 4, "gc: futex words must be 4 bytes");
_Static_assert(sizeof(GCState) == sizeof(int), "gc: GCState must be int-sized");

/* Protocol violation on a path that may run in the signal handler: only
 * write() and abort(), both async-signal-safe (POSIX); lengths are compile
 * time constants, no strlen/panic/log/assert. */
#define gc_sig_fail(msg) gc_sig_fail_n("" msg, sizeof(msg) - 1)
static void gc_sig_fail_n(const char *msg, size_t len)
{
    static const char pfx[] = "panic: gc: ";
    ssize_t r = write(STDERR_FILENO, pfx, sizeof(pfx) - 1);
    r = write(STDERR_FILENO, msg, len);
    r = write(STDERR_FILENO, "\n", 1);
    (void)r;
    abort();
}

/* Join the stop set. Everything this thread did to the heap before is
 * sequenced before this acq_rel RMW, hence happens-before the GC's closing
 * CAS (same word, later in MO). Signal safe: one atomic RMW + a syscall.
 * Each P joins at most once at a time; an overflow of the count means a
 * broken enter/leave pairing. */
void kl_enter_safepoint(void)
{
    /* bounded CAS instead of a blind add: refuse BEFORE the word changes, so
     * an overflow can never carry into the CLOSED bit, and no new stop may
     * register while the gate is closed (every participant is already in) */
    uint32_t cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire);
    for (;;) {
        if (cur & GC_GATE_CLOSED) gc_sig_fail("enter while the stop gate is closed");
        if ((cur & GC_GATE_COUNT) == GC_GATE_COUNT) gc_sig_fail("stop count overflow");
        if (atomic_compare_exchange_weak_explicit(&gc.nstopped, &cur, cur + 1,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            break;
        }
    }
    futex_wake_all(&gc.nstopped);
}

/* Leave the stop set, waiting while the gate is closed. Never called with
 * gc.lock held: the GC may need that lock inside the STW it holds the gate
 * for. The successful acq_rel CAS reads the gate opening (or a later RMW in
 * its release sequence), so every GC write before opening -- the published
 * phase included -- happens-before the caller's next heap access. The
 * trailing acquire phase load is then ordered after that synchronization.
 * Signal safe: atomics and futex only, no lock, no malloc. */
static void leave_safepoint(void)
{
    uint32_t cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire);
    for (;;) {
        if (cur & GC_GATE_CLOSED) {
            GC_TEST_LEAVE_WAIT_HOOK(); /* observed CLOSED, about to wait */
            futex_wait(&gc.nstopped, cur);
            cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire);
            continue;
        }
        /* Release too: a leave without a matching enter would make the GC
         * close on a stop set that is not complete */
        if ((cur & GC_GATE_COUNT) == 0) gc_sig_fail("leave without a matching enter");
        if (atomic_compare_exchange_weak_explicit(&gc.nstopped, &cur, cur - 1,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            break;
        }
    }
    (void)gc_phase(); /* first observation of the phase after resuming */
}

void kl_leave_safepoint(void)
{
    /* the caller reads errno of its system call after this */
    int saved = errno;

    leave_safepoint();
    /* a new stop may start right after the gate opened: poll before the heap */
    kl_safepoint_poll();

    errno = saved;
}

/* Stop the calling thread until the GC ends; no-op when none is active.
 * Runs in the SIGSEGV handler: keeps errno, no lock, no malloc. */
static void safepoint_slow(void)
{
    if (!gc_is_active()) return;
    int saved = errno;
    kl_enter_safepoint();
    while (gc_is_active()) futex_wait(&gc.active, 1);
    leave_safepoint();
    errno = saved;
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

/* Wait until exactly n mutators are stopped, then close the gate in the
 * same CAS: no mutator can leave between "all stopped" and the STW work.
 * The CAS fails if anyone joined or left meanwhile, and is simply retried.
 * More than n stopped is a broken enter/leave pairing (one P counted twice
 * could hide another P that still runs): refuse it, Release too. */
static void gc_wait_stopped(int n)
{
    uint32_t cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire);
    for (;;) {
        if (cur & GC_GATE_CLOSED) panic("gc: stop gate already closed");
        if ((cur & GC_GATE_COUNT) > (uint32_t)n) {
            panic("gc: %u mutators stopped, only %d participate",
                  (unsigned)(cur & GC_GATE_COUNT), n);
        }
        if ((cur & GC_GATE_COUNT) < (uint32_t)n) {
            GC_TEST_CLOSE_WAIT_HOOK(); /* not all stopped, about to wait */
            futex_wait(&gc.nstopped, cur);
            cur = atomic_load_explicit(&gc.nstopped, memory_order_acquire);
            continue;
        }
        if (atomic_compare_exchange_weak_explicit(&gc.nstopped, &cur, cur | GC_GATE_CLOSED,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            GC_TEST_CLOSED_HOOK(); /* gate closed, STW work not started */
            return;
        }
    }
}

/* Start the world again: the phase is already published (release), then
 * the gate opens with an acq_rel RMW -- the release every leaving CAS
 * synchronizes with -- and only then the fault path is released. */
static void gc_start_world(void)
{
    protect_page(PROT_READ | PROT_WRITE);
    atomic_fetch_and_explicit(&gc.nstopped, ~GC_GATE_CLOSED, memory_order_acq_rel);
    futex_wake_all(&gc.nstopped);
    atomic_store_explicit(&gc.active, 0, memory_order_release);
    futex_wake_all(&gc.active);
}

/* The real CMS cycle (step 10B): STW-1 publishes GC_CO_MARK and RESUMES the
 * world; the GC thread consumes filled barrier buffers while mutators run
 * (empty whitelist: nothing is expanded concurrently); STW-2 stops the world
 * again, re-checks force_full and takes the Remark or the full fallback;
 * VERIFY is mandatory on both paths; one sweep, one finalize, GC_DONE, then
 * the world resumes. Both pauses use the same stop gate. */

static void gc_cms_collect(void)
{
    gc_stop_world();
    gc_wait_stopped(kl_p_count());
    double start = gc_cms_begin();
    gc_start_world();
    GC_TEST_COMARK_HOOK(); /* world resumed in GC_CO_MARK, before co-mark */

    gc_co_mark(); /* concurrent with the mutators */

    gc_stop_world();
    GC_TEST_STW2_HOOK(); /* STW-2 requested, mutators not yet stopped */
    gc_wait_stopped(kl_p_count());
    gc_cms_finish_mark();
    gc_verify_run(NULL);
    gc.stats.cms_cycles++; /* world stopped: no reader races */
    gc_cms_finish(start);
    gc_start_world();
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
        pthread_mutex_unlock(&gc.lock);

        if (gc.mode == GC_MODE_CMS) {
            gc_cms_collect();
        } else {
            /* one mutator per P, each stops at its next safepoint */
            gc_stop_world();
            gc_wait_stopped(kl_p_count());
            gc_do_collect();
            gc_start_world();
        }

        GC_TEST_PUBLISH_HOOK(); /* world resumed, batch sealed, not published */
        pthread_mutex_lock(&gc.lock);
        gc_publish_batch();
        GC_TEST_PUBLISHED_HOOK(); /* gc.lock held: record only, never block */
    }
    pthread_mutex_unlock(&gc.lock);
    return NULL;
}

static size_t gc_collect_request(int pressure)
{
    /* hard checks, Release too (the gc_alloc_block precedent): a collection
     * needs every scheduler mutator started (gc_ready), and only a P thread
     * may request one -- the STW waits for kl_p_count() mutators, a thread
     * without a P would be counted as stopped (docs §3.4.1 rule 5) */
    if (!atomic_load_explicit(&gc.ready, memory_order_acquire)) {
        panic("gc: collection requested before gc_ready or after gc_stop");
    }
    GC_TEST_REQUEST_READY_HOOK(); /* passed the lock-free check, lock not taken */
    ThreadState *ts = kl_m_current();
    if (!ts || !ts->p) panic("gc: collection requested by a thread without a P");
    pthread_mutex_lock(&gc.lock);
    /* the ready check above is a fast path only: gc_quiesce closes the door
     * under gc.lock, so re-check here, where the ticket is registered */
    if (gc.quiesced) {
        GC_TEST_REJECT_HOOK(); /* gc.lock held, nothing registered: record only */
        pthread_mutex_unlock(&gc.lock);
        panic("gc: collection requested after gc_quiesce");
    }
    Processor *p = ts->p;
    uint64_t ticket = gc_register_request(p, pressure);
    pthread_cond_signal(&gc.cond);

    /* stopped while waiting: the GC thread counts this mutator as stopped */
    kl_enter_safepoint();
    while (gc.done < ticket) pthread_cond_wait(&gc.done_cond, &gc.lock);
    /* completion observed, result not consumed; a test hook may drop and
     * retake gc.lock here, never block while holding it */
    GC_TEST_PRECONSUME_HOOK();

    /* the result of OUR cycle, under gc.lock (mutex HB with the publisher);
     * still counted stopped, so no heap access yet */
    size_t freed = gc_consume_result(p);
    pthread_mutex_unlock(&gc.lock);
    GC_TEST_TICKET_UNLOCKED_HOOK(); /* unlocked, still counted stopped */

    /* Leave through the gate only after unlocking: a later cycle may hold
     * the gate closed and need gc.lock inside its STW. The gated leave
     * establishes HB with whatever cycle is current, independent of the
     * cycle whose result was just read. */
    kl_leave_safepoint();
    return freed;
}

size_t gc_collect(void) { return gc_collect_request(0); }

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
    /* KOALA_GC selects the collection mode: full (default) keeps the
     * current STW mark & sweep; cms runs the experimental concurrent mark
     * (docs/koala_gc_cms_v1.md, step 10B); any other value falls back to
     * full
     */
    const char *mode = getenv("KOALA_GC");
    gc.mode = GC_MODE_FULL;
    if (mode && strcmp(mode, "cms") == 0) {
        /* experimental (step 10B): only class fields carry the write
         * barrier; VERIFY panics on any missed mark */
        gc.mode = GC_MODE_CMS;
    }

    const char *max = getenv("KOALA_GC_MAX");
    gc.max_size = max ? gc_parse_size(max) : GC_DEFAULT_MAX_SIZE;
    log_debug("gc: max size %zu bytes", gc.max_size);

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
    gc_wb_queue_init(&gc.wbq);
    atomic_store_explicit(&gc.force_full, 0, memory_order_release);
    /* WBBuffer preallocation happens in gc_ready, not here: gc_init runs
     * before init_threads (docs §3.1 startup window), kl_p_count() is 0 */
    atomic_store_explicit(&gc.state, GC_DONE, memory_order_relaxed);
    atomic_store_explicit(&gc.ready, 0, memory_order_relaxed);

    /* initialized here, not statically: a forked child starts afresh */
    pthread_mutex_init(&gc.lock, NULL);
    pthread_cond_init(&gc.cond, NULL);
    pthread_cond_init(&gc.done_cond, NULL);
    gc.requests = 0;
    gc.done = 0;
    gc.cutoff = 0;
    gc.pressure_pending = 0;
    gc.quit = 0;
    gc.quiesced = 0;
    /* the signal path needs these exact objects lock-free (see gc_sig_fail) */
    if (!atomic_is_lock_free(&gc.nstopped) || !atomic_is_lock_free(&gc.active) ||
        !atomic_is_lock_free(&gc.state)) {
        panic("gc: safepoint atomics are not lock-free on this platform");
    }
    if ((uintptr_t)&gc.nstopped % 4 || (uintptr_t)&gc.active % 4) {
        panic("gc: futex words are not 4-byte aligned");
    }
    safepoint_init();
    if (pthread_create(&gc.thread, NULL, gc_thread_main, NULL) != 0) {
        panic("gc: cannot start the GC thread");
    }
}

/* Publish that the runtime can collect: every scheduler mutator is started.
 * Until then gc_refill / gc_alloc_block never trigger a collection and
 * gc_collect must not be called (the stop-the-world could not finish).
 */
void gc_ready(void)
{
    /* One gc.lock critical section from the quiesced check to the ready
     * publish, the same lock gc_quiesce closes the door under: the two are
     * totally ordered, so ready==1 && quiesced==1 can never be observed.
     * The buffer setup below only mallocs (no gc.lock, no GC allocation, no
     * allocator lock), so holding gc.lock here nests nothing. Quiescence is
     * one-way within a gc_init lifetime: never reopen. */
    pthread_mutex_lock(&gc.lock);
    if (gc.quiesced) {
        pthread_mutex_unlock(&gc.lock);
        panic("gc: gc_ready after gc_quiesce");
    }

    /* Preallocate one write barrier buffer per P (docs §2.3); plain malloc,
     * never gc_alloc. Here, not in gc_init: every scheduler mutator is
     * started now, so kl_p_count() is final. The barrier stays off until
     * GC_CO_MARK, which requires a collection, which requires gc.ready --
     * no record can precede this. Idempotent for a re-entered runtime.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        if (!p->wb) {
            p->wb = gc_wb_alloc();
            if (!p->wb) panic("gc: cannot preallocate write barrier buffer");
        }
        if (!p->nb) {
            p->nb = gc_nb_new();
            if (!p->nb) panic("gc: cannot preallocate new-black buffer");
        }
    }

    atomic_store_explicit(&gc.ready, 1, memory_order_release);
    pthread_mutex_unlock(&gc.lock);
}

static void gc_free_list(List *list)
{
    GCLarge *lg, *nxt;
    list_foreach_safe(lg, nxt, link, list) {
        gc_free(&lg->hdr);
    }
}

/* Exit quiescence (docs §3.1 exit window), a strict precondition check, not
 * a drain: under the synchronous request model every requester waits for
 * and consumes its own cycle, so at the exit point no request, cycle or
 * unconsumed result may exist; any such state panics. The checks and the
 * door closing happen in one gc.lock critical section, the same one that
 * registers tickets (gc_collect_request re-checks quiesced under it), so no
 * request can slip in between. Must run before any runtime resource is torn
 * down (static types, G resources, the worker stop-count rebalance).
 * Idempotent; the door never reopens in this gc_init lifetime. */
void gc_quiesce(void)
{
    pthread_mutex_lock(&gc.lock);
    if (gc.quiesced) {
        pthread_mutex_unlock(&gc.lock);
        return;
    }

    /* hard checks, Release too: tearing down under a live cycle corrupts */
    if (gc.done != gc.requests) panic("gc: quiesce with a pending collection request");
    if (gc_phase() != GC_DONE) panic("gc: quiesce outside GC_DONE");
    if (gc_wb_enabled()) panic("gc: quiesce with the write barrier on");
    if (atomic_load_explicit(&gc.force_full, memory_order_acquire))
        panic("gc: quiesce with force_full set");
    if (gc.pressure_pending) panic("gc: quiesce with a pending pressure request");
    if (wsdq_size(&gc.gray_dq) != 0 || gc.wbq.filled_head || gc.wbq.filled_tail)
        panic("gc: quiesce with GC queues not empty");
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        if (p->gc_request.ticket) panic("gc: quiesce with an unconsumed request on P%d", i);
        if (p->wb && p->wb->count) panic("gc: quiesce with barrier records on P%d", i);
        if (p->nb && (p->nb->head || p->nb->tail))
            panic("gc: quiesce with new-black records on P%d", i);
    }
    /* close the door: allocation never triggers, gc_collect panics */
    atomic_store_explicit(&gc.ready, 0, memory_order_release);
    gc.quiesced = 1;
    pthread_mutex_unlock(&gc.lock);
}

int gc_quiesced(void)
{
    pthread_mutex_lock(&gc.lock);
    int q = gc.quiesced;
    pthread_mutex_unlock(&gc.lock);
    return q;
}

void gc_stop(void)
{
    gc_quiesce();
    pthread_mutex_lock(&gc.lock);
    gc.quit = 1;
    pthread_cond_signal(&gc.cond);
    pthread_mutex_unlock(&gc.lock);
    pthread_join(gc.thread, NULL);
    /* no GC thread any more: nothing may collect, and a thread without a P
     * may allocate again (teardown window, see gc_alloc_block) */
    atomic_store_explicit(&gc.ready, 0, memory_order_release);
    safepoint_fini();
}

void gc_fini(void)
{
    gc_stop();

    ASSERT(gc_phase() == GC_DONE);
    gc_flush_mcaches();

    /* release the write barrier buffers: every P-local one, then the queue's
     * filled + free lists (docs §2.3). Plain malloc memory, not GC blocks.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        gc_wb_free(p->wb);
        p->wb = NULL;
        gc_nb_delete(p->nb);
        p->nb = NULL;
    }
    gc_wb_queue_fini(&gc.wbq);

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
