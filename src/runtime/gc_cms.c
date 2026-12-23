/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "co/co.h"
#include "gc.h"
#include "gcwb.h"
#include "hashmap.h"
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
    GC_FULL,       /* STW: the whole mark & sweep flow (stw mode and cms fallback) */
    GC_MARK_ROOTS, /* STW-1: snapshot roots + running ks stacks (cms) */
    GC_CO_MARK,    /* concurrent mark: drain gray deque + consume barriers (cms) */
    GC_REMARK,     /* STW-2: drain barriers + gray deque + lagging ks (cms) */
    GC_CO_SWEEP,   /* concurrent sweep, epoch protected (cms) */
} GCState;

typedef enum _GCColor {
    GC_COLOR_WHITE = 1,
    GC_COLOR_GRAY,
    GC_COLOR_BLACK,
} GCColor;

/*
 * Collector mode, selected by KOALA_GC_MODE (stw by default).
 * GC_MODE_STW keeps the original stop-the-world path; GC_MODE_CMS opts into
 * concurrent mark & sweep. The cms logic is added incrementally (issue gh-146);
 * until then both modes run the stw path.
 */
typedef enum _GCMode {
    GC_MODE_STW = 0,
    GC_MODE_CMS,
} GCMode;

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
    /*
     * The 8B alignment padding made explicit: it costs no extra memory and
     * is reserved for future per-object use (an object hash, concurrent
     * mark bits, or a debug-build magic). Shared by small and large blocks.
     */
    uint64_t reserved;
} __attribute__((aligned(16))) GCHeader;

/*
 * Large and perm blocks are calloc'ed with this 48-byte prefix. sweep_epoch
 * lives here rather than in GCHeader because only large blocks need it;
 * small slots are stamp-free, their span carries the sweep_epoch (§7.2).
 * hdr stays the last 16B so GC_HEADER(ptr) = (GCHeader *)ptr - 1 holds.
 */
typedef struct _GCLarge {
    List link;
    /*
     * Sweep-protection stamp: the collection cycle in which this block was
     * allocated or last swept. The concurrent sweeper skips a block whose
     * sweep_epoch equals the current gc.cycle (born or already swept this
     * cycle, §7.3); a lagging stamp means it still needs sweeping. 32-bit:
     * compared by equality and re-stamped every cycle, so wrap-around
     * cannot alias a stale stamp.
     */
    uint32_t sweep_epoch;
    /* reserved for future large-block use */
    uint32_t reserved;
    GCHeader hdr;
} GCLarge;

/* counters read racily by other threads (estimates), written atomically */
#define CNT_ADD(x, n) __atomic_fetch_add(&(x), (n), __ATOMIC_RELAXED)
#define CNT_SUB(x, n) __atomic_fetch_sub(&(x), (n), __ATOMIC_RELAXED)
#define CNT_GET(x)    __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define CNT_SET(x, n) __atomic_store_n(&(x), (n), __ATOMIC_RELAXED)

_Static_assert(sizeof(GCHeader) == 16, "GCHeader must be 16 bytes");
_Static_assert(sizeof(GCLarge) == 48, "GCLarge must be 48 bytes");

#define GC_HEADER(ptr) ((GCHeader *)(ptr) - 1)
#define GC_LARGE(h)    ((GCLarge *)((char *)(h) - offsetof(GCLarge, hdr)))

/*
 * Color access. Relaxed byte atomics compile to the same load/store as a plain
 * access on the supported targets, so the stw fast path is unchanged. CMS adds
 * acquire/release ordering at the scan/blacken and barrier points (step 3).
 */
#define GC_COLOR_GET(hdr)    __atomic_load_n(&(hdr)->color, __ATOMIC_RELAXED)
#define GC_COLOR_SET(hdr, c) __atomic_store_n(&(hdr)->color, (c), __ATOMIC_RELAXED)

/*
 * G2 contract guard (§7.1, debug only): _free/on_free hooks must not allocate
 * GC memory. The depth is per thread because hooks run on the GC thread and
 * on mutators (sweep-on-take) while other mutators allocate freely;
 * gc_alloc_block asserts on it. A counter, not a bit: a violating hook nests.
 */
#ifndef NDEBUG
static _Thread_local int in_free_hook;
#define FREE_HOOK_ENTER() (in_free_hook++)
#define FREE_HOOK_LEAVE() (in_free_hook--)
#else
#define FREE_HOOK_ENTER() ((void)0)
#define FREE_HOOK_LEAVE() ((void)0)
#endif

/* max of used_size, set by KOALA_GC_MAX, e.g. 512M, 2G */
#define GC_DEFAULT_MAX_SIZE ((size_t)1 << 30)

/* first-trigger floor; the minimum grows with P, see gc_min_trigger */
#define GC_MIN_TRIGGER ((size_t)8 << 20)

/* keep at least this many bytes of empty spans mapped before madvise */
#define GC_EMPTY_KEEP_MIN ((size_t)4 << 20)

/* growth of the minor trigger over live bytes, KOALA_GC_PERCENT; 100 = 2x live */
#define GC_DEFAULT_PERCENT 100
/* upper bound of KOALA_GC_PERCENT, keeps live * percent far from overflow */
#define GC_MAX_PERCENT 10000

/* the full-GC valve as a fixed percent of max_size, not configurable (§9.1) */
#define GC_MAJOR_PERCENT 80

/* every global of the collector */
typedef struct _GCHeap {
    /*
     * phase of the running collection, GC_DONE outside a collection; written
     * release / read acquire so mutators observe phase publishes (cms).
     * _Atomic fields use the C11 atomic_*_explicit accessors (the __atomic
     * builtins reject _Atomic-qualified addresses on clang).
     */
    _Atomic GCState state;

    /*
     * Global collection cycle counter, advanced once per cycle (GC_FULL
     * included, M5). Span/large sweep_epoch stamps are compared against it
     * by equality; 32-bit is wrap-safe because every stamp is refreshed each
     * cycle, so none can lag a full 2^32 cycles (design §2.4/§7).
     */
    uint32_t cycle;

    /*
     * Snapshot epoch of the running cms mark cycle (§5): gc.cycle + 1, set at
     * STW-1 and equal to gc.cycle after Remark advances the cycle. A G's
     * gc_epoch == snap_epoch means its stack is already covered this cycle.
     */
    uint32_t snap_epoch;

    /* collector mode: GC_MODE_STW (default) or GC_MODE_CMS, KOALA_GC_MODE */
    GCMode mode;

#ifndef NDEBUG
    /*
     * VERIFY (§11.1, step 5.1a): debug/asan builds only, compiled out of
     * release entirely (no runtime switch). While the pass runs gc_mark
     * checks black instead of shading; GC thread only, world stopped, so
     * plain fields need no atomics
     */
    int verifying;
    /* block whose children VERIFY is checking, panic context (NULL = root) */
    void *verify_parent;

    /*
     * Snapshot bitmap (§11.3, step 5.1b): bypass membership set of the blocks
     * reachable at STW-1, built with an independent traversal (no colors, no
     * gray_dq), audited at the Remark fixpoint. Opt-in (snap_enabled) until
     * step 6 wires the remaining containers: a dict mutation without barriers
     * would false-positive. GC thread only, world stopped at build/check
     */
    int snapshotting;
    int snap_enabled;
    int snap_active;
    HashMap snap_map;
    void **snap_stack;
    int snap_top;
    int snap_cap;
#endif

    /*
     * trigger gate: closed until gc_ready (cms startup window); stw keeps it
     * open. gc_fini_fast closes it permanently
     */
    int gate_open;
    /* gc_fini_fast ran once */
    int stopped;

    /*
     * growth of the minor trigger over live bytes, KOALA_GC_PERCENT (100 =
     * 2x live, like GOGC): starts a concurrent cycle in cms, drives the only
     * collection trigger in stw
     */
    int minor_percent;

    /*
     * a collection marks and sweeps only blocks whose age is below this;
     * 255 = every non-perm block
     */
    uint8_t age_threshold;

    /*
     * block lists, every block has a GCLarge prefix:
     *   large_list: ordinary blocks, swept when unreachable;
     *   perm_list:  permanent blocks, never swept;
     *   root_list:  permanent blocks whose _mark is called as a root
     */
    List large_list;
    List perm_list;
    List root_list;

    /* span allocator of small blocks: arenas, central lists, empty pool */
    GCSpanHeap spans;

    /*
     * normal blocks alive after the last sweep (old included), and blocks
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

    /*
     * minor trigger: an allocation collects when the heap would exceed this
     * many bytes; reset after each collection to live * (1 + minor_percent/100),
     * floored at gc_min_trigger, capped at max_size (stw) or major_base (cms).
     * Retuned by the tail with mutators running (cms): read/written via CNT_*
     */
    size_t minor_trigger;
    /*
     * cms full-GC pressure valve (GOMEMLIMIT-like): max_size - headroom, where
     * headroom = max(max_size * (100 - GC_MAJOR_PERCENT)/100, min_trigger).
     * The ratio is fixed, not configurable. Reaching the valve sets force_full
     * so the cycle falls back to a full STW collection (§9.1); deferred to
     * max_size when live itself nears the valve (anti-thrash). Unused by stw.
     * Retuned by the tail with mutators running: read/written via CNT_*
     */
    size_t major_trigger;
    /*
     * normal blocks allocated since the last collection, perm/root excluded;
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
    /*
     * guards stats, hooks, requests, done, quit and the conds below; the
     * single-P path runs without it: the caller is the only thread
     */
    pthread_mutex_t lock;
    /* signaled when a collection is requested or quit is set */
    pthread_cond_t cond;
    /* broadcast when a collection ends, wakes gc_collect callers */
    pthread_cond_t done_cond;

    /*
     * collection tickets, multi-P path only: requests counts gc_collect
     * calls, done is the last ticket served; one collection serves every
     * request made before it started. The single-P path never touches them,
     * so the GC thread never mistakes an inline collection for its own work
     */
    uint64_t requests;
    uint64_t done;
    /*
     * freed bytes of the last served ticket, snapshotted under gc.lock when
     * done is published: gc.stats.last may already be memset by the next
     * cycle before a woken waiter reads it (review R-B)
     */
    size_t done_freed;
    /* set by gc_fini: the GC thread exits */
    int quit;

    /*
     * 1 from gc_stop_world to gc_start_world: every mutator must stop;
     * a stopped mutator futex-waits on it until it is 0 again
     */
    _Atomic uint32_t active;
    /*
     * mutators that do not touch the heap now: stopped at a safepoint, or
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
    .minor_percent = GC_DEFAULT_PERCENT,
};

static const char *gc_state_names[] = {
    "DONE", "FULL", "MARK_ROOTS", "CO_MARK", "REMARK", "CO_SWEEP",
};

/*
 * phase publish: release store / acquire load (cms mutators derive the barrier
 * from the phase; stw only ever sees DONE/FULL)
 */
#define GC_STATE_GET()  atomic_load_explicit(&gc.state, memory_order_acquire)
#define GC_STATE_SET(s) atomic_store_explicit(&gc.state, (s), memory_order_release)

static void gc_switch(GCState state)
{
    log_debug("gc: %s -> %s", gc_state_names[GC_STATE_GET()], gc_state_names[state]);
    GC_STATE_SET(state);
}

/* cms allocation-time collection gate, defined in the CMS mark section */
static void gc_cms_alloc_gate(size_t incoming);

/* sweep of one exclusively owned span, defined in the Sweep section (§7.1) */
static void gc_sweep_span(GCSpan *s, GCCycleStats *last);

/*---------------------------------------------------------------------------+
 |   Allocation                                                              |
 +---------------------------------------------------------------------------*/

/* bytes of the heap, headers included; an estimate while mutators run */
static size_t gc_used_total(void) { return CNT_GET(gc.used_size); }

/*
 *  slow path of a small allocation: hand back the current span, settle the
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

    /* collect at the trigger (settled used); the sweep returns every span, cur[] included */
    if (gc.mode == GC_MODE_CMS) {
        gc_cms_alloc_gate(0);
    } else {
        if (CNT_GET(gc.used_size) >= CNT_GET(gc.minor_trigger)) gc_collect();
        if (CNT_GET(gc.used_size) > gc.max_size) {
            panic("gc: out of memory, used %zu bytes exceeds max %zu bytes", CNT_GET(gc.used_size),
                  gc.max_size);
        }
    }

    /* stamp an empty span taken with the current cycle (§7.2, G1) */
    GCSpan *s = gc_span_get(&gc.spans, sc, p->id, gc.cycle);

    /*
     * sweep-on-take (§7.1): a lagging partial span was detached under the
     * central lock and is now P-exclusive; sweep it here, outside every lock
     * (hooks, freelist return and atomic counters, S3), before allocating
     * into it. Only CO_SWEEP hands out lagging spans: the cycle advances at
     * Remark, so during CO_MARK every central stamp still equals gc.cycle.
     */
    if (s->sweep_epoch != gc.cycle) {
        gc_sweep_span(s, &gc.stats.last);

        /*
         * G2: a _free/on_free hook that breaks the contract and allocates GC
         * memory re-enters gc_refill and installs its own cur[sc]; never
         * overwrite it (the inner span would leak). Hand the swept outer
         * span back to the central list and use the inner one instead.
         */
        if (mc->cur[sc]) {
            gc_span_put(&gc.spans, s);
            return mc->cur[sc];
        }
    }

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
    /*
     * §4.1: allocate black during concurrent mark; read the phase here, after the
     * slow path (which may collect), never cached at allocation entry
     */
    uint8_t color = GC_COLOR_WHITE;
    if (gc.mode == GC_MODE_CMS && GC_STATE_GET() == GC_CO_MARK) color = GC_COLOR_BLACK;
    GC_COLOR_SET(hdr, color);
    hdr->kind = kind;
    hdr->flags = GC_F_SMALL;
    mc->local_bytes += s->slot_size;
    mc->local_count++;
    log_trace("gc: alloc %p size %d kind %d small", hdr + 1, size, kind);
    return hdr + 1;
}

static void *gc_alloc_block(int size, uint8_t kind, uint8_t age, List *list)
{
    /*
     * cms mutators allocate during CO_MARK (black) and CO_SWEEP (white); STW
     * phases never allocate. stw only ever sees GC_DONE here. Snapshot the
     * state once: the tail flips CO_SWEEP->DONE concurrently while mutators
     * run, so a separate load per term could straddle that legal flip and
     * fail spuriously (every load lands in a different state).
     */
    GCState state = GC_STATE_GET();
    ASSERT(state == GC_DONE || state == GC_CO_MARK || state == GC_CO_SWEEP);
#ifndef NDEBUG
    /* G2: a sweep-time hook must not allocate GC memory (contract in gc.h) */
    ASSERT(!in_free_hook);
#endif
    if (size < 0) panic("gc: negative size %d", size);
    if (size == 0) size = 16;

    /* a normal small block is a slot of the P's span */
    ThreadState *ts = kl_m_current();
    if (age != 255 && size <= GC_SMALL_MAX && ts && ts->p) {
        return gc_alloc_small(ts->p, gc_size_class((size_t)size), size, kind);
    }

    /*
     * large, perm and root blocks: a GCLarge prefix, linked under gc.lock.
     * A thread without a P lands here too; it must never allocate during a
     * collection (the GC_DONE assert above): the sweep walks large_list
     * without the lock.
     */
    size_t total = sizeof(GCLarge) + (size_t)size;

    /*
     * unlike the small slow path (settled used >= trigger), the incoming
     * block counts here: a single large allocation may be huge on its own
     */
    if (gc.mode == GC_MODE_CMS) {
        gc_cms_alloc_gate(total);
    } else {
        if (gc_used_total() + total > CNT_GET(gc.minor_trigger)) gc_collect();
        if (gc_used_total() + total > gc.max_size) {
            panic("gc: out of memory, used %zu + %zu bytes exceeds max %zu bytes", gc_used_total(),
                  total, gc.max_size);
        }
    }

    /*
     * gh-155: a normal large block born on a P links into the P's private
     * birth list without gc.lock, so a high-churn string/bytes workload no
     * longer convoys on the sweeper's batch lock. Only the owner appends;
     * every STW flush (gc_flush_mcaches) splices the births into large_list
     * before any walk. CO_MARK births merge at STW-2 before Remark scans
     * them; CO_SWEEP births carry the current stamp and are skipped anyway,
     * swept next cycle after the merge. gc.cycle is read unlocked here: it
     * only advances with the world stopped, never under a running mutator.
     * perm/root blocks and threads without a P keep the global locked path.
     */
    List *births = list;
    int locked = 1;
    if (age != 255 && list == &gc.large_list && ts && ts->p) {
        births = &ts->p->mc.large_births;
        locked = 0;
    }

    if (locked) pthread_mutex_lock(&gc.lock);
    GCLarge *lg = calloc(1, total);
    if (!lg) {
        log_fatal("gc: calloc %zu bytes failed", total);
        abort();
    }

    /*
     * large blocks come from libc, not the arenas, so they miss the arena's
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
    /*
     * §7.3 (R3): stamp at allocation, calloc's zero is not a valid stamp.
     * CO_MARK births carry the old cycle (swept black -> white this cycle),
     * CO_SWEEP births carry the current one (skipped by the epoch check).
     */
    lg->sweep_epoch = gc.cycle;
    /* §4.1: black during concurrent mark; perm (age 255) never blackens (A3) */
    uint8_t color = GC_COLOR_WHITE;
    if (gc.mode == GC_MODE_CMS && age != 255 && GC_STATE_GET() == GC_CO_MARK) color = GC_COLOR_BLACK;
    GC_COLOR_SET(hdr, color);
    hdr->kind = kind;
    hdr->age = age;
    if (list == &gc.root_list) hdr->flags = GC_F_ROOT;
    log_trace("gc: alloc %p size %d kind %d age %d", hdr + 1, size, kind, age);

    list_push_back(births, &lg->link);
    CNT_ADD(gc.used_size, total);
    /* perm blocks are not normal: gc.count feeds gc_normal_count */
    if (age != 255) CNT_ADD(gc.count, 1);
    if (age == 255) {
        CNT_ADD(gc.nr_perm, 1);
        gc.perm_size += total;
    }
    if (locked) pthread_mutex_unlock(&gc.lock);
    return hdr + 1;
}

void *gc_alloc(int size) { return gc_alloc_block(size, GC_KIND_OBJECT, 0, &gc.large_list); }

/*
 * perm blocks are never marked, scanned or freed;
 * a root one is traced by its _mark each collection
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

/*
 * Release the internals of a small slot and return it to its span's freelist.
 * The span must be exclusively owned (by a P or the sweeper) or the world
 * stopped. No lock is taken: the _free hook may malloc or take locks (S3).
 * used_size is decremented by the caller (the sweep, R2).
 */
static void gc_free_small(GCHeader *hdr)
{
    log_trace("gc: free %p size %u kind %d age %d", hdr + 1, hdr->size, hdr->kind, hdr->age);
    if (hdr->kind == GC_KIND_OBJECT) {
        Object *obj = (Object *)(hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp && tp->_free) {
            FREE_HOOK_ENTER();
            tp->_free(obj);
            FREE_HOOK_LEAVE();
        }
    }

    GC_COLOR_SET(hdr, 0); /* FREE */
#ifndef NDEBUG
    /*
     * poison the payload past the freelist next word (its first 8 bytes);
     * the header and the next pointer must stay intact
     */
    GCSpan *s = gc_span_of(hdr);
    memset((char *)hdr + GC_SLOT_HDR + 8, 0xDB, s->slot_size - GC_SLOT_HDR - 8);
#endif
    gc_span_free_slot(gc_span_of(hdr), hdr);
}

/* unlink a large block from its list; gc.lock held or the world stopped */
static void gc_large_unlink(GCLarge *lg)
{
    list_remove(&lg->link);
}

/*
 * Release a large block already unlinked from its list. No lock held: the
 * _free hook may malloc or take locks (S3). used_size is decremented by the
 * caller (the sweep, R2); perm bookkeeping stays here.
 */
static void gc_large_release(GCHeader *hdr)
{
    log_trace("gc: free %p size %u kind %d age %d", hdr + 1, hdr->size, hdr->kind, hdr->age);
    if (hdr->kind == GC_KIND_OBJECT) {
        Object *obj = (Object *)(hdr + 1);
        TypeObject *tp = OB_TYPE(obj);
        if (tp && tp->_free) {
            FREE_HOOK_ENTER();
            tp->_free(obj);
            FREE_HOOK_LEAVE();
        }
    }

    if (hdr->age == 255) {
        CNT_ADD(gc.nr_perm, -1);
        gc.perm_size -= sizeof(GCLarge) + hdr->size;
    }
    free(GC_LARGE(hdr));
}

/*
 * internal: no mutator frees a block, the sweep and gc_fini do;
 * gc.lock held, or every mutator stopped
 */
static void gc_free(GCHeader *hdr)
{
    if (hdr->flags & GC_F_SMALL) {
        gc_free_small(hdr);
        return;
    }
    gc_large_unlink(GC_LARGE(hdr));
    gc_large_release(hdr);
}

/*---------------------------------------------------------------------------+
 |   Mark                                                                    |
 +---------------------------------------------------------------------------*/

#ifndef NDEBUG
/*
 * VERIFY failure (§11.1): panic, never repair. Uses panic rather than ASSERT
 * so the diagnostic (object/type/parent) is always printed, not just the
 * bare assertion text.
 */
static void gc_verify_fail(void *ptr, GCHeader *hdr)
{
    const char *name = "?";
    if (hdr->kind == GC_KIND_OBJECT) name = OB_TYPE(ptr)->name;
    panic("gc verify: %p (type %s, color %d) reachable from %p but not black",
          ptr, name, GC_COLOR_GET(hdr), gc.verify_parent);
}

/*
 * Snapshot bitmap node (§11.3): the HashMapEntry must be first, the map
 * casts entries back to nodes. The map is the bypass "bitmap": scattered
 * span addresses rule out a literal bit array, membership is the semantics
 */
typedef struct _GCSnapNode {
    HashMapEntry entry;
    void *ptr;
} GCSnapNode;

static int gc_snap_equal(void *a, void *b)
{
    return ((GCSnapNode *)a)->ptr == ((GCSnapNode *)b)->ptr;
}

/* record one block: dedup through the map, queue new members for expansion */
static void gc_snap_record(void *ptr)
{
    GCSnapNode *node = malloc(sizeof(*node));
    ASSERT(node != NULL);
    node->ptr = ptr;
    hashmap_entry_init(&node->entry, mem_hash(&ptr, sizeof(ptr)));
    if (hashmap_put_absent(&gc.snap_map, &node->entry) < 0) {
        free(node); /* already a member */
        return;
    }

    /* independent work stack, grows on demand; never the gray deque */
    if (gc.snap_top == gc.snap_cap) {
        int cap = gc.snap_cap * 2;
        if (cap == 0) cap = 64;
        void **stack = realloc(gc.snap_stack, (size_t)cap * sizeof(void *));
        ASSERT(stack != NULL);
        gc.snap_stack = stack;
        gc.snap_cap = cap;
    }
    gc.snap_stack[gc.snap_top++] = ptr;
}
#endif

void gc_mark(void *ptr)
{
    if (!ptr) return;

    GCHeader *hdr = GC_HEADER(ptr);
    ASSERT(GC_COLOR_GET(hdr) != 0); /* marking a FREE slot is a dangling reference */

    if (hdr->age >= gc.age_threshold) return;

#ifndef NDEBUG
    /*
     * Snapshot bitmap (§11.3): record membership only, never color. Runs
     * before the color check so roots already grayed by the STW-1 root mark
     * still enter the bitmap
     */
    if (gc.snapshotting) {
        ASSERT(!gc.verifying);
        gc_snap_record(ptr);
        return;
    }

    /* VERIFY (§11.1): check only — a reachable block must already be black */
    if (gc.verifying) {
        if (GC_COLOR_GET(hdr) != GC_COLOR_BLACK) gc_verify_fail(ptr, hdr);
        return;
    }
#endif

    if (GC_COLOR_GET(hdr) != GC_COLOR_WHITE) return;

    if (hdr->kind == GC_KIND_BYTES) {
        /* no references, nothing to scan */
        GC_COLOR_SET(hdr, GC_COLOR_BLACK);
        return;
    }

    if (hdr->kind == GC_KIND_OBJECT && (OB_TYPE(ptr)->flags & TP_FLAGS_NOSCAN)) {
        /* scalar-only instance: blacken without queueing it for a scan */
        GC_COLOR_SET(hdr, GC_COLOR_BLACK);
        return;
    }

    ASSERT(hdr->kind == GC_KIND_OBJECT || hdr->kind == GC_KIND_VALUES);
    log_trace("gc: gray %p", ptr);
    GC_COLOR_SET(hdr, GC_COLOR_GRAY);
    wsdq_push(&gc.gray_dq, ptr);
}

/* defined in the write barrier section below */
static Object *wb_value_obj(TValue *v);

void gc_mark_value(TValue *val)
{
    Object *obj = NULL;

    if (GC_STATE_GET() == GC_CO_MARK) {
        /*
         * §8.2 double-read: a mutator may be seqlock-writing this slot (§8.1).
         * Read tag, payload, acquire fence, tag again; a changed tag means an
         * in-flight overwrite whose old value the write barrier already shaded
         * and whose new value is snapshot-reachable or black-new, so skipping
         * loses nothing. The nil sentinel (a write in progress) is skipped too.
         */
        uintptr_t tag1 = __atomic_load_n(&val->tag, __ATOMIC_ACQUIRE);
        if (tag1 == TAG_NIL) return;
        if (tag1 == TAG_OBJECT) {
            /* relaxed load: the double-read below validates it (R-A) */
            obj = (Object *)__atomic_load_n(&val->obj, __ATOMIC_RELAXED);
        } else if (tag1 > TAG_OBJECT) {
            /* the tag word is the itab pointer; it is stable type meta */
            IntfTable *itab = (IntfTable *)tag1;
            if (tp_is_ref_type(itab->tp)) obj = (Object *)__atomic_load_n(&val->obj, __ATOMIC_RELAXED);
        } else {
            return; /* scalar payload, no reference */
        }
        atomic_thread_fence(memory_order_acquire);
        uintptr_t tag2 = __atomic_load_n(&val->tag, __ATOMIC_ACQUIRE);
        if (tag1 != tag2) return;
    } else {
        obj = wb_value_obj(val);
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
    if (ks->cf && ks->cf->code) end += ks->cf->code->max_call_args;
    for (TValue *v = ks->stack_base; v < end; v++) {
        gc_mark_value(v);
    }

    /* slots hold the addresses of Object* locals of natives */
    for (ShadowStack *ss = ks->shadow; ss; ss = ss->back) {
        for (uint32_t i = 0; i < ss->count; i++) gc_mark(*(Object **)ss->slots[i]);
    }
}

/*---------------------------------------------------------------------------+
 |   CMS lazy stack scan (issue gh-146 step 3, design §5)                    |
 +---------------------------------------------------------------------------*/

int gc_is_co_mark(void) { return GC_STATE_GET() == GC_CO_MARK; }

void gc_g_spawn_epoch(KoalaState *ks)
{
    /*
     * A G spawned during concurrent mark has an empty stack; its fn/args live in
     * the black TaskObject (§3.2), so the snapshot already covers it. Stamp the
     * running epoch so neither channel rescans it. Outside a cycle, epoch 0.
     */
    uint32_t epoch = 0;
    if (GC_STATE_GET() == GC_CO_MARK) epoch = gc.snap_epoch;
    atomic_store_explicit(&ks->gc_epoch, epoch, memory_order_relaxed);
    atomic_store_explicit(&ks->gc_scanning, 0, memory_order_relaxed);
}

void gc_stack_wait_scan(KoalaState *ks)
{
    /* the GC thread holds the claim while scanning; wait it out (rare, short) */
    while (atomic_load_explicit(&ks->gc_scanning, memory_order_acquire) != 0) {
        /* spin: the scan of one stack is bounded and the GC thread runs freely */
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield" ::: "memory");
#endif
    }
}

/*
 * Shade the stack roots of a frozen G into the owner P's barrier buffer (the
 * switch-in channel runs on a mutator, which must not push the GC gray deque).
 * Same walk as gc_mark_stack, but each reference is recorded, not grayed; the GC
 * thread marks and scans the records when it consumes the buffer.
 */
static void gc_stack_shade_roots(KoalaState *ks)
{
    CallFrame *cf = ks->cf;
    while (cf) {
        gc_wb_shade_ptr(cf->code);
        gc_wb_shade_ptr(cf->module);
        cf = cf->back;
    }

    TValue *end = ks->stack_top;
    if (ks->cf && ks->cf->code) end += ks->cf->code->max_call_args;
    for (TValue *v = ks->stack_base; v < end; v++) {
        Object *obj = wb_value_obj(v);
        if (obj) gc_wb_shade_ptr(obj);
    }

    for (ShadowStack *ss = ks->shadow; ss; ss = ss->back) {
        for (uint32_t i = 0; i < ss->count; i++) gc_wb_shade_ptr(*(Object **)ss->slots[i]);
    }
}

/* publish the scan: stamp the epoch, then release the claim (A1-style ordering) */
static void gc_stack_scan_done(KoalaState *ks)
{
    atomic_store_explicit(&ks->gc_epoch, gc.snap_epoch, memory_order_release);
    atomic_store_explicit(&ks->gc_scanning, 0, memory_order_release);
}

/*
 * GC-thread channel: scan a G already claimed by kl_g_claim_frozen (the claim is
 * held under sched.lock, so the stack cannot be freed mid-scan). The GC thread
 * owns the gray deque, so gc_mark_stack grays children directly.
 */
static void gc_stack_scan_claimed(KoalaState *ks)
{
    if (ks->stack_base) gc_mark_stack(ks);
    gc_stack_scan_done(ks);
}

void gc_stack_scan_switch_in(KoalaState *ks)
{
    if (GC_STATE_GET() != GC_CO_MARK) return;
    for (;;) {
        if (atomic_load_explicit(&ks->gc_epoch, memory_order_acquire) == gc.snap_epoch) return;
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(&ks->gc_scanning, &expected, 1,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            /* won the claim: shade the stack roots into this P's buffer */
            if (atomic_load_explicit(&ks->gc_epoch, memory_order_acquire) != gc.snap_epoch) {
                if (ks->stack_base) gc_stack_shade_roots(ks);
                atomic_store_explicit(&ks->gc_epoch, gc.snap_epoch, memory_order_release);
            }
            atomic_store_explicit(&ks->gc_scanning, 0, memory_order_release);
            return;
        }
        /* the GC thread holds the claim: wait for its scan, then re-check */
        gc_stack_wait_scan(ks);
    }
}

/* gray every root block via its type's _mark (shared by stw and cms STW-1) */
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

/* expand the children of one gray block (object _mark or values array) */
static void gc_scan_body(void *ptr, GCHeader *hdr)
{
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
}

/*
 * Scan one gray block. A1 (§3.3/§8.3): cms keeps the block gray while scanning
 * and release-blackens only after _mark/values complete, so a mutator barrier
 * that acquire-reads black knows the scan effects are already visible (a black
 * unit's old refs need no shade). stw blackens before the scan: no concurrent
 * reader exists, behavior unchanged.
 */
static void gc_scan_one(void *ptr)
{
    GCHeader *hdr = GC_HEADER(ptr);
    if (gc.mode == GC_MODE_CMS) {
        gc_scan_body(ptr, hdr);
        __atomic_store_n(&hdr->color, GC_COLOR_BLACK, __ATOMIC_RELEASE);
    } else {
        GC_COLOR_SET(hdr, GC_COLOR_BLACK);
        gc_scan_body(ptr, hdr);
    }
    gc.stats.last.scanned++;
}

static void gc_scan(void)
{
    void *ptr;
    while ((ptr = wsdq_pop(&gc.gray_dq))) gc_scan_one(ptr);
    log_debug("gc: mark, %zu scanned", gc.stats.last.scanned);
}

/*---------------------------------------------------------------------------+
 |   Write barrier (SATB deletion barrier, issue gh-146 step 2)               |
 +---------------------------------------------------------------------------*/

/*
 * Record one old reference into the current P's WBCache (design §3.4). The
 * buffer is a P resource (Processor.wb), sibling of MCache: only the owner P
 * writes it, so the push fast path is lock-free. Lazily allocated on the first
 * record; freed per P in gc_fini.
 */
static void gc_wb_record(void *obj) { gc_wb_push(&kl_p_current()->wb, obj); }

/*
 * The object a value references, NULL for scalars/nil. Same extraction as
 * gc_mark_value / _kl_gc_value_obj: a plain ref, or an intf whose type is a
 * reference type.
 */
static Object *wb_value_obj(TValue *v)
{
    if (is_ref(v)) return v->obj;
    if (is_intf(v)) {
        IntfTable *itab = (IntfTable *)v->itab;
        if (tp_is_ref_type(itab->tp)) return v->obj;
    }
    return NULL;
}

/*
 * Record one old value: skip NULL, type objects and perm/old blocks (never
 * collected), else push it into the owner buffer. Recording only, no recolor.
 */
static void wb_shade_value(TValue *v)
{
    Object *obj = wb_value_obj(v);
    if (!obj) return;
    if (OB_TYPE(obj) == &type_type) return;

    GCHeader *hdr = GC_HEADER(obj);
    if (hdr->age >= gc.age_threshold) return;
    gc_wb_record(obj);
}

/*
 * Is the scan unit black? Acquire load pairs with the GC's release blacken
 * after scan (A1/§8.3): black means fully scanned, so its old refs are already
 * covered and need no shade. A NULL unit is treated as not black (shade).
 */
static int wb_unit_black(void *blk)
{
    if (!blk) return 0;
    GCHeader *hdr = GC_HEADER(blk);
    return __atomic_load_n(&hdr->color, __ATOMIC_ACQUIRE) == GC_COLOR_BLACK;
}

/*
 * Three-step ordered store (§8.1): publish the nil sentinel (release) so a
 * concurrent scanner sees "being written", write the payload, then release the
 * new tag. A scanner that reads nil skips the slot (§8.2). Only used during
 * CO_MARK, when a scanner may read the slot concurrently.
 */
static void wb_seqlock_store(TValue *slot, TValue val)
{
    __atomic_store_n(&slot->tag, (uintptr_t)TAG_NIL, __ATOMIC_RELEASE);
    /*
     * seqlock writer fence (review R-A): a release store orders only earlier
     * writes, not the payload write below it. On a weak-memory target the
     * payload could become visible before the nil sentinel; a scanner would
     * then read old tag / new payload / old tag and pass the double-read with
     * a mismatched value. The fence is the standard seqlock smp_wmb, free on
     * x86 (stores are never reordered there).
     */
    atomic_thread_fence(memory_order_release);
    memcpy(&slot->ival, &val.ival, sizeof(uint64_t));
    __atomic_store_n(&slot->tag, val.tag, __ATOMIC_RELEASE);
}

/*
 * SATB deletion barrier for one TValue slot (contract in gc.h). `blk` must
 * be the scan unit that covers this slot — the VALUES block for list
 * elements, the instance for its fields (§8.5) — not the logical owner: a
 * black host does not imply its storage was scanned (A2/C3, §3.1).
 */
void gc_wb_store(void *blk, TValue *slot, TValue val)
{
    /* outside concurrent mark there is no scanner: a plain store suffices */
    if (GC_STATE_GET() != GC_CO_MARK) {
        *slot = val;
        return;
    }

    /* shade the old value and store in one safepoint-free region (§3.1) */
    TValue old = *slot;
    if (!wb_unit_black(blk)) wb_shade_value(&old);
    wb_seqlock_store(slot, val);
}

/*
 * Single-slot store without a scan unit, the counterpart of gc_wb_store: the
 * slot's old content is nil (finish's result, B1-R), so there is nothing to
 * shade and no `blk` to check. The value is snapshot-reachable or black-new.
 * During CO_MARK a scanner may double-read the slot, so use the same ordered
 * store as the barrier (§8.1).
 */
void gc_wb_store_one(TValue *slot, TValue val)
{
    if (GC_STATE_GET() != GC_CO_MARK) {
        *slot = val;
        return;
    }
    wb_seqlock_store(slot, val);
}

void gc_wb_store_ptr(void *owner, void **slot, void *val)
{
    if (GC_STATE_GET() != GC_CO_MARK) {
        *slot = val;
        return;
    }

    /*
     * shade the old storage block unless the logical owner is black (a black
     * owner has already grayed its storage), then release-publish the pointer.
     */
    void *old = *slot;
    if (old && !wb_unit_black(owner)) {
        GCHeader *hdr = GC_HEADER(old);
        if (hdr->age < gc.age_threshold) gc_wb_record(old);
    }
    __atomic_store_n(slot, val, __ATOMIC_RELEASE);
}

void gc_wb_shade(void *blk, TValue *vals, size_t n)
{
    if (GC_STATE_GET() != GC_CO_MARK) return;
    if (wb_unit_black(blk)) return;
    for (size_t i = 0; i < n; i++) wb_shade_value(&vals[i]);
}

void gc_wb_shade_ptr(void *ptr)
{
    if (GC_STATE_GET() != GC_CO_MARK) return;
    if (!ptr) return;

    GCHeader *hdr = GC_HEADER(ptr);
    if (hdr->age >= gc.age_threshold) return;
    gc_wb_record(ptr);
}

void gc_wb_values_move(void *blk, TValue *dst, const TValue *src, size_t n)
{
    /* shade the destination's old values only if the scan unit is not black */
    if (GC_STATE_GET() == GC_CO_MARK && !wb_unit_black(blk)) {
        for (size_t i = 0; i < n; i++) wb_shade_value(&dst[i]);
    }
    memmove(dst, src, n * sizeof(TValue));
}

/*---------------------------------------------------------------------------+
 |   Sweep                                                                   |
 +---------------------------------------------------------------------------*/

/*
 * STW: give every P's held spans back to the central lists and settle the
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

    /*
     * gh-155: splice every P's large births into large_list. World stopped,
     * so no owner appends; gc.lock keeps the walk consistent with the
     * global-path births of P-less threads. After this every heap walk
     * (mark verify, reset colors, sweep, fini) sees the complete list.
     */
    pthread_mutex_lock(&gc.lock);
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        List *e;
        while ((e = list_pop_front(&mc->large_births)) != NULL) {
            list_push_back(&gc.large_list, e);
        }
    }
    pthread_mutex_unlock(&gc.lock);
}

/*
 * STW: re-classify a swept span. `cur` is the list it is on now; a span that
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

/*
 * Sweep the used slots of one exclusively owned span (the GC sweeper, a
 * sweep-on-take mutator, or the stopped world); FREE slots (color 0) are
 * skipped. The stats counters are atomic: mutators participate via
 * sweep-on-take while the GC thread sweeps other spans (R2).
 */
static void gc_sweep_span(GCSpan *s, GCCycleStats *last)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (GC_COLOR_GET(hdr) == 0) continue; /* FREE */

        /* old blocks are not marked, keep them */
        if (hdr->age >= gc.age_threshold) {
            CNT_ADD(gc.nr_normal, 1);
            CNT_ADD(last->old, 1);
            CNT_ADD(last->old_size, (size_t)s->slot_size);
            continue;
        }

        if (GC_COLOR_GET(hdr) == GC_COLOR_WHITE) {
            if (gc.hooks.on_free) {
                FREE_HOOK_ENTER();
                gc.hooks.on_free(hdr + 1, hdr->kind, hdr->size);
                FREE_HOOK_LEAVE();
            }
            CNT_ADD(last->freed, 1);
            CNT_ADD(last->freed_size, (size_t)s->slot_size);
            gc_free_small(hdr);
            CNT_SUB(gc.used_size, (size_t)s->slot_size);
        } else {
            ASSERT(GC_COLOR_GET(hdr) == GC_COLOR_BLACK);
            GC_COLOR_SET(hdr, GC_COLOR_WHITE);
            if (hdr->age < 254) hdr->age++;
            CNT_ADD(gc.nr_normal, 1);
            CNT_ADD(last->alive, 1);
            CNT_ADD(last->alive_size, (size_t)s->slot_size);
        }
    }

    /* swept this cycle: sweep-on-take skips it until the cycle advances */
    s->sweep_epoch = gc.cycle;
}

/*
 * STW small sweep: walk every central span once (partial first, then full; a
 * swept span never moves back to a list already walked). Used by the stw mode
 * and the cms full fallback; the cms normal path sweeps small spans
 * concurrently on the GC thread instead (gc_co_sweep, §7.1).
 */
static void gc_sweep_small(void)
{
    GCCycleStats *last = &gc.stats.last;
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
}

/*
 * Decide one large block (§7.3): epoch first, then color — a CO_SWEEP birth
 * is white with the current stamp and must never be freed. Survivors are
 * flipped, stamped and counted here. Returns 1 for garbage the caller must
 * unlink (under gc.lock or with the world stopped) and then release with
 * gc_large_sweep_free.
 */
static int gc_large_sweep_one(GCLarge *lg, GCCycleStats *last)
{
    GCHeader *hdr = &lg->hdr;
    size_t total = sizeof(GCLarge) + hdr->size;

    /* born or swept this cycle: never free, never flip (already white) */
    if (lg->sweep_epoch == gc.cycle) return 0;

    /* old blocks are not marked, keep them */
    if (hdr->age >= gc.age_threshold) {
        CNT_ADD(gc.nr_normal, 1);
        CNT_ADD(last->old, 1);
        CNT_ADD(last->old_size, total);
        return 0;
    }

    if (GC_COLOR_GET(hdr) == GC_COLOR_WHITE) return 1;

    ASSERT(GC_COLOR_GET(hdr) == GC_COLOR_BLACK);
    GC_COLOR_SET(hdr, GC_COLOR_WHITE);
    if (hdr->age < 254) hdr->age++;
    /* survived: stamp the cycle so a later pass skips it (§7.3) */
    lg->sweep_epoch = gc.cycle;
    CNT_ADD(gc.nr_normal, 1);
    CNT_ADD(last->alive, 1);
    CNT_ADD(last->alive_size, total);
    return 0;
}

/*
 * Release one large garbage block already unlinked from its list: the
 * on_free hook, stats, libc free and the used_size decrement, all outside
 * any lock (S3).
 */
static void gc_large_sweep_free(GCLarge *lg, GCCycleStats *last)
{
    GCHeader *hdr = &lg->hdr;
    size_t total = sizeof(GCLarge) + hdr->size;
    if (gc.hooks.on_free) {
        FREE_HOOK_ENTER();
        gc.hooks.on_free(hdr + 1, hdr->kind, hdr->size);
        FREE_HOOK_LEAVE();
    }
    CNT_ADD(last->freed, 1);
    CNT_ADD(last->freed_size, total);
    gc_large_release(hdr);
    CNT_SUB(gc.used_size, total);
}

/*
 * STW large sweep: stw mode and the cms full fallback (world stopped, the
 * list walk needs no lock). The cms normal path sweeps large blocks
 * concurrently on the GC thread instead (gc_co_sweep_large, §7.3).
 */
static void gc_sweep_large(void)
{
    GCCycleStats *last = &gc.stats.last;
    GCLarge *lg, *nxt;
    list_foreach_safe(lg, nxt, link, &gc.large_list) {
        if (!gc_large_sweep_one(lg, last)) continue;
        gc_large_unlink(lg);
        gc_large_sweep_free(lg, last);
    }

    /*
     * R2: the totals are maintained per block above (atomic add/sub), never
     * recomputed here: a concurrent mutator's increments must survive. perm
     * blocks are never swept and stay counted in used_size.
     */
}

/* the complete STW sweep: stw mode and the cms full fallback */
static void gc_sweep(void)
{
    gc_sweep_small();
    gc_sweep_large();

    GCCycleStats *last = &gc.stats.last;
    log_debug("gc: sweep, freed %zu (%zu bytes), alive %zu (%zu bytes), old %zu", last->freed,
              last->freed_size, last->alive, last->alive_size, last->old);
}

/* large sweep batch: garbage unlinked / nodes examined per gc.lock hold */
#define GC_LARGE_BATCH 8
#define GC_LARGE_SCAN  64

/*
 * CO_SWEEP large-block sweep on the GC thread (§7.3): walk large_list under
 * gc.lock in small batches, unlinking lagging WHITE garbage; the hooks, libc
 * free and counter updates run outside the lock (S3). Survivors flip/stamp
 * in place under the lock (the barrier is off outside CO_MARK). Mutators
 * only append to the list — they never free GC blocks — and every birth
 * carries the current stamp (R3), so the cursor stays valid across the
 * unlocked window and one head-to-tail pass terminates with no block swept
 * twice. Epoch before color: CO_SWEEP births are white, current-stamped.
 */
static void gc_co_sweep_large(void)
{
    GCCycleStats *last = &gc.stats.last;
    List garbage;
    init_list(&garbage);
    GCLarge *cursor = NULL; /* next node to examine, NULL = start at the head */
    int batches = 0;

    for (;;) {
        pthread_mutex_lock(&gc.lock);
        GCLarge *lg;
        if (cursor) {
            lg = cursor;
        } else {
            lg = list_first(&gc.large_list, GCLarge, link);
        }
        int taken = 0, seen = 0;
        while (lg && taken < GC_LARGE_BATCH && seen < GC_LARGE_SCAN) {
            GCLarge *nxt = list_next(lg, link, &gc.large_list);
            seen++;
            if (gc_large_sweep_one(lg, last)) {
                list_remove(&lg->link);
                list_push_back(&garbage, &lg->link);
                taken++;
            }
            lg = nxt;
        }
        cursor = lg;
        pthread_mutex_unlock(&gc.lock);

        /* S3: hooks, libc free and used_size outside the lock */
        List *entry;
        while ((entry = list_pop_front(&garbage)) != NULL) {
            gc_large_sweep_free(list_entry(entry, GCLarge, link), last);
        }

        if (!cursor) break;
        /*
         * gh-155: mutator large births no longer take gc.lock (per-P birth
         * lists), so yielding after every batch only stalls the sweep and
         * stretches the floating-garbage window. Yield sparsely, for the
         * remaining lock users (perm/root, P-less threads) and single-core
         * time sharing.
         */
        batches++;
        if ((batches & 7) == 0) sched_yield();
    }
}

/*
 * CO_SWEEP small-object sweep on the GC thread (§7.1, R1 take-away): detach
 * every lagging span of a class in one lock hold (review R-C), sweep each
 * exclusively (hooks, freelist return and atomic counters all outside the
 * lock, S3), then re-classify it under the lock. A mutator taking a lagging
 * span sweeps it itself at take (sweep-on-take, gc_refill), so no span is
 * ever touched by two threads.
 * Completeness (G6): every lagging span is on a central list at CO_SWEEP
 * entry (Remark flushed the mcaches), and a span returned by a mutator during
 * CO_SWEEP carries the current stamp, so each class walk terminates. Large
 * blocks follow in the same phase (gc_co_sweep_large, §7.3): every block is
 * on large_list at entry and mutators only append current-stamped births,
 * so that pass terminates too.
 * force_full set here stays for the next Remark (G4); quit does not abort:
 * gc_fini_fast joins this thread and requires GC_DONE, the cycle finishes.
 */
static void gc_co_sweep(void)
{
    GCCycleStats *last = &gc.stats.last;
    int batch = 0;

    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];

        /*
         * One-shot detach (review R-C): move every lagging span of both lists
         * onto a private list under a single lock hold. Re-scanning from the
         * list heads per span walked the whole swept partial list for each
         * full span, O(|partial|*|full|) under the central lock, blocking
         * gc_refill/gc_span_get. G6 keeps this complete: no lagging span can
         * appear on central afterwards (mutator takes sweep and stamp before
         * returning). Mutators may take fresh empty spans meanwhile; the
         * detached ones are GC-exclusive until re-classified below.
         */
        List to_sweep;
        init_list(&to_sweep);
        pthread_mutex_lock(&c->lock);
        GCSpan *s, *snxt;
        list_foreach_safe(s, snxt, link, &c->partial) {
            if (s->sweep_epoch != gc.cycle) {
                list_remove(&s->link);
                /* GC-exclusive while detached */
                s->owner = -2;
                list_push_back(&to_sweep, &s->link);
            }
        }
        list_foreach_safe(s, snxt, link, &c->full) {
            if (s->sweep_epoch != gc.cycle) {
                list_remove(&s->link);
                s->owner = -2;
                list_push_back(&to_sweep, &s->link);
            }
        }
        pthread_mutex_unlock(&c->lock);

        list_foreach_safe(s, snxt, link, &to_sweep) {
            list_remove(&s->link);

            /* exclusive: no P and no other sweeper can see this span */
            gc_sweep_span(s, last);

            pthread_mutex_lock(&c->lock);
            s->owner = -1;
            if (s->nfree == s->nslots) {
                s->bump = 0;
                s->freelist = NULL;
                /* G3: central -> heap lock order, never the reverse */
                pthread_mutex_lock(&gc.spans.lock);
                list_push_back(&gc.spans.empty_ready, &s->link);
                gc.spans.nempty_ready++;
                pthread_mutex_unlock(&gc.spans.lock);
            } else if (s->nfree > 0) {
                list_push_back(&c->partial, &s->link);
            } else {
                list_push_back(&c->full, &s->link);
            }
            pthread_mutex_unlock(&c->lock);

            /* yield to the mutators every few spans */
            batch++;
            if (batch >= 8) {
                batch = 0;
                sched_yield();
            }
        }
    }

    /* large blocks: gc.lock batch protocol (§7.3), same CO_SWEEP phase */
    gc_co_sweep_large();

    log_debug("gc: co-sweep, freed %zu (%zu bytes), alive %zu (%zu bytes), old %zu", last->freed,
              last->freed_size, last->alive, last->alive_size, last->old);
}

/*---------------------------------------------------------------------------+
 |   CMS concurrent mark (issue gh-146 step 3)                               |
 +---------------------------------------------------------------------------*/

/* defined in the Collect section below */
static double gc_now_ms(void);

/*
 * S1 wait bound (B3, §2.1): CO_MARK waits at most this long for suspended stacks
 * to drain before requesting STW-2; the remainder is caught by Remark step 5.
 */
#define GC_S1_WAIT_MS 50.0

/*
 * Async minor-trigger kick (§9.2): wake the GC thread for one cycle and return
 * at once, so the allocating mutator keeps running while the cycle marks and
 * sweeps concurrently. Register a request only when none is pending
 * (done == requests): a running or already requested cycle serves the trigger,
 * no second request is queued. Explicit gc.collect and the over-max OOM gate
 * keep the synchronous ticket path (they must observe the freed heap).
 */
static void gc_cms_kick(void)
{
    pthread_mutex_lock(&gc.lock);
    if (gc.done == gc.requests) {
        gc.requests++;
        pthread_cond_signal(&gc.cond);
    }
    pthread_mutex_unlock(&gc.lock);
}

/*
 * Allocation-time collection gate for cms (§4/§9). A running cycle is not
 * restarted by the minor trigger (the concurrent cycle is async); it starts a
 * cycle from DONE. The major valve (used >= major_trigger) sets force_full so
 * the cycle falls back to a full STW collection at Remark. Over-max pressure
 * forces a full fallback AND waits one collection (the ticket path also waits
 * out a running cycle); only still over max afterwards is a true OOM panic.
 * incoming is the bytes about to be allocated (0 for the small slow path).
 */
static void gc_cms_alloc_gate(size_t incoming)
{
    size_t used = CNT_GET(gc.used_size) + incoming;
    if (used > gc.max_size) {
        gc_wb_force_full();
        if (gc.gate_open) gc_collect();
        used = CNT_GET(gc.used_size) + incoming;
        if (used > gc.max_size) {
            panic("gc: out of memory, used %zu bytes exceeds max %zu bytes", used, gc.max_size);
        }
        return;
    }

    /*
     * startup window: before gc_ready the workers may not be up, so no trigger
     * collection (over-max above still applies); stw never enters this gate
     */
    if (!gc.gate_open) return;

    /* major pressure valve: force the running/next cycle to a full STW GC */
    if (used >= CNT_GET(gc.major_trigger)) gc_wb_force_full();
    /*
     * kick only from DONE: between the tail's CO_SWEEP->DONE publish and the
     * ticket's done publish a kick is skipped; the next refill retries (§9.2)
     */
    if (GC_STATE_GET() == GC_DONE && used >= CNT_GET(gc.minor_trigger)) gc_cms_kick();
}

/*
 * Mark the stable TaskStruct fields (result/group). Safe in every phase:
 * neither is ever freed by release_exec, result is written once by finish
 * (seqlock-published, gc_wb_store_one) and immutable afterwards, group is
 * fixed at spawn. A finished G leaves sched.all at finish, so in later cycles
 * its ks is reached only by the Task object's gray scan: result must be
 * marked there too, or the outcome is swept (B1-R).
 */
void gc_g_mark_stable(KoalaState *ks)
{
    TaskStruct *t = &ks->task;
    gc_mark_value(&t->result);
    gc_mark(t->group);
}

/*
 * Mark the volatile TaskStruct metadata (fn/args/nargs). Called only with the
 * world stopped (stw FULL, cms STW-1/Remark/FULL): release_exec frees args and
 * clears fn concurrently during CO_MARK, so the gray scan of a ks must not
 * touch them there (B1). STW-1 marks every live G's metadata, and later
 * mutations are snapshot-covered: spawn stores are black-new, and
 * co_clear_call deletes refs already marked.
 */
void gc_g_mark_meta(KoalaState *ks)
{
    TaskStruct *t = &ks->task;
    gc_mark(t->fn);
    for (int i = 0; i < t->nargs; i++) gc_mark_value(&t->args[i]);
}

/*
 * STW-1 root callback (§2.4): gray the Task object, mark the metadata of every
 * live G (B1), and scan the stack of a G running on an M (frozen at the
 * safepoint), stamping its epoch. Suspended G are left to the CO_MARK dual
 * channel; their stacks must not be scanned here.
 */
static void gc_mark_g_root_cms(void *ptr)
{
    KoalaState *ks = ptr;
    gc_mark(ks);
    gc_g_mark_stable(ks);
    gc_g_mark_meta(ks);
    if (ks->ts && ks->ts->current == ks && ks->stack_base) {
        gc_mark_stack(ks);
        atomic_store_explicit(&ks->gc_epoch, gc.snap_epoch, memory_order_release);
    }
}

/* STW-1: root_list + globals (root _mark) + running ks stacks only */
static void gc_mark_roots_cms(void)
{
    gc_mark_root_list();
    kl_p_mark(gc_mark_g_root_cms);
    log_debug("gc: cms mark roots, %ld gray", (long)wsdq_size(&gc.gray_dq));
}

/* mark every record of a consumed buffer (white->gray); black/gray are skipped */
static void gc_consume_records(WBCache *wb)
{
    for (int i = 0; i < wb->n; i++) gc_mark(wb->objs[i]);
    gc_wb_return(wb);
}

/*
 * CO_MARK (§2.3): the GC thread expands the gray deque and consumes barrier
 * records while mutators run, and scans frozen suspended stacks (GC-thread
 * channel). Ends when gray + filled drain and no frozen stack lags (S1), or
 * force_full is set, or the S1 wait bound (B3) expires; Remark catches the rest.
 */
static void gc_co_mark(void)
{
    KoalaState *claimed[64];
    double deadline = gc_now_ms() + GC_S1_WAIT_MS;
    for (;;) {
        if (gc_wb_force_full_get()) break;

        WBCache *wb = gc_wb_take_filled();
        if (wb) gc_consume_records(wb);

        gc_scan();

        int n = kl_g_claim_frozen(claimed, 64, gc.snap_epoch);
        for (int i = 0; i < n; i++) gc_stack_scan_claimed(claimed[i]);

        if (wsdq_size(&gc.gray_dq) == 0 && gc_wb_filled_count() == 0 && n == 0) break;
        if (gc_now_ms() > deadline) break;
    }
}

#ifndef NDEBUG
/*
 * VERIFY scan of one black block: mirror gc_mark's scan eligibility. BYTES
 * blocks and NOSCAN (scalar-only) objects carry no heap children, so a black
 * one needs no child check; only OBJECT (_mark) and VALUES blocks are scanned.
 */
static void gc_verify_scan(void *ptr, GCHeader *hdr)
{
    if (hdr->kind == GC_KIND_BYTES) return;
    if (hdr->kind == GC_KIND_OBJECT && (OB_TYPE(ptr)->flags & TP_FLAGS_NOSCAN)) return;
    gc.verify_parent = ptr;
    gc_scan_body(ptr, hdr);
}

/* VERIFY one span: no gray; every black block's children already black */
static void gc_verify_span(GCSpan *s)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        int color = GC_COLOR_GET(hdr);
        if (color == 0) continue; /* FREE slot */
        if (hdr->age >= gc.age_threshold) continue; /* A3: never colored */

        void *ptr = (void *)(hdr + 1);
        if (color == GC_COLOR_GRAY) gc_verify_fail(ptr, hdr);
        if (color == GC_COLOR_BLACK) gc_verify_scan(ptr, hdr);
    }
}

/*
 * VERIFY (§11.1, step 5.1a), world stopped at the Remark fixpoint (or the
 * fallback re-mark): check only, never color/queue/repair. E3:
 *  ① perm and age>=threshold blocks are never colored (A3), skip them;
 *  ② no gray anywhere: the deque is empty and no stray gray block exists;
 *  ③ every black block's children are non-white. With black roots and no
 *    gray, ③ inductively gives "reachable => black" without a second
 *    traversal: roots are checked here and every black block's children
 *    are checked by the whole-heap walk (new-black unscanned objects
 *    included, §3.2 theorem).
 */
static void gc_verify_marked(void)
{
    /*
     * Precondition: the caller flushed every mcache at STW-2 before Remark /
     * fallback. A span still held in cur[] is invisible to the whole-heap
     * walk below, which covers only the central partial/full lists; assert
     * it so a missing flush fails loudly instead of silently skipping blocks.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
        ASSERT(list_empty(&mc->large_births));
    }

    if (wsdq_size(&gc.gray_dq) != 0) {
        panic("gc verify: gray deque not empty at the Remark fixpoint (%ld)",
              (long)wsdq_size(&gc.gray_dq));
    }

    gc.verifying = 1;

    /*
     * roots: root_list referents + every alive G (the ks itself must be
     * black; its meta/stack are checked by the heap walk's kl_g_mark —
     * world stopped, so a G finished during CO_MARK has fn/args cleared
     * and its stack unbound, and reading them is safe)
     */
    gc.verify_parent = NULL;
    gc_mark_root_list();
    kl_p_mark(gc_mark);

    /* whole heap: central partial/full (mcaches flushed at STW-2) + large */
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        GCSpan *s;
        list_foreach(s, link, &c->partial) gc_verify_span(s);
        list_foreach(s, link, &c->full) gc_verify_span(s);
    }
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) {
        if (lg->hdr.age >= gc.age_threshold) continue;
        void *ptr = (void *)(&lg->hdr + 1);
        int color = GC_COLOR_GET(&lg->hdr);
        if (color == GC_COLOR_GRAY) gc_verify_fail(ptr, &lg->hdr);
        if (color == GC_COLOR_BLACK) gc_verify_scan(ptr, &lg->hdr);
    }

    gc.verify_parent = NULL;
    gc.verifying = 0;
}

/*
 * Build the bitmap at STW-1, world stopped, after the normal root mark.
 * E1: kl_p_mark walks every live G (sched.all), and outside CO_MARK
 * kl_g_mark scans meta + stack, so suspended/runq stacks are covered too —
 * a lazy-channel miss would otherwise shrink the bitmap silently.
 * B2: this O(heap) pass inflates STW-1, debug pause data is not a benchmark
 */
static void gc_snapshot_build(void)
{
    if (!gc.snap_enabled) return;
    ASSERT(!gc.snap_active);
    ASSERT(GC_STATE_GET() == GC_MARK_ROOTS);

    hashmap_init(&gc.snap_map, gc_snap_equal);
    gc.snap_active = 1;
    gc.snapshotting = 1;

    gc_mark_root_list(); /* root _mark expands the globals */
    kl_p_mark(gc_mark);  /* every live G: meta + stack, world stopped */

    /* expand the independent stack: children record, never color */
    while (gc.snap_top > 0) {
        void *ptr = gc.snap_stack[--gc.snap_top];
        GCHeader *hdr = GC_HEADER(ptr);
        if (hdr->kind == GC_KIND_BYTES) continue;
        if (hdr->kind == GC_KIND_OBJECT && (OB_TYPE(ptr)->flags & TP_FLAGS_NOSCAN)) continue;
        gc_scan_body(ptr, hdr);
    }

    gc.snapshotting = 0;
}

/* free one bitmap node (the entry is the node's first member) */
static void gc_snap_free(void *entry, void *arg)
{
    (void)arg;
    free(entry);
}

/* drop a pending bitmap without auditing (fallback re-marks from scratch) */
static void gc_snapshot_discard(void)
{
    if (!gc.snap_active) return;
    hashmap_fini(&gc.snap_map, gc_snap_free, NULL);
    gc.snap_active = 0;
    gc.snap_top = 0;
}

/*
 * Remark-end audit (§11.3): every snapshot-reachable block must be marked.
 * Stronger than VERIFY: a block that became floating garbage after STW-1
 * still has to be non-white if a missed barrier dropped it. The fallback
 * path discards instead: gc_reset_colors whites everything and the re-mark
 * from current roots may legally leave snapshot garbage white
 */
static void gc_snapshot_check(void)
{
    if (!gc.snap_active) return;

    HashMapIter it;
    hashmap_iter_init(&gc.snap_map, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        GCSnapNode *node = (GCSnapNode *)hashmap_iter_entry(&it);
        GCHeader *hdr = GC_HEADER(node->ptr);
        if (GC_COLOR_GET(hdr) != GC_COLOR_WHITE) continue;

        const char *name = "?";
        if (hdr->kind == GC_KIND_OBJECT) name = OB_TYPE(node->ptr)->name;
        panic("gc snapshot: %p (type %s) snapshot-reachable but unmarked",
              node->ptr, name);
    }

    gc_snapshot_discard();
}
#endif /* !NDEBUG */

/*
 * GC_REMARK (§6), world stopped: collect every barrier record (filled + each P's
 * partial), mark the increments, drain the gray deque to a fixpoint, then scan
 * the few lagging ks (S1 remainder). Advances the cycle and clears force_full.
 * No full root/stack rescan and no new-black rescan: SATB + lazy stack make them
 * unnecessary (§3.2/§5).
 */
static void gc_remark(void)
{
    WBCache *wb;
    while ((wb = gc_wb_take_filled())) gc_consume_records(wb);
    for (int i = 0; i < kl_p_count(); i++) {
        WBCache *cur = kl_p_at(i)->wb;
        if (cur && cur->n > 0) {
            for (int j = 0; j < cur->n; j++) gc_mark(cur->objs[j]);
            cur->n = 0; /* consume in place, leave the buffer for reuse */
        }
    }

    gc_scan();

    KoalaState *claimed[64];
    int n;
    while ((n = kl_g_claim_frozen(claimed, 64, gc.snap_epoch)) > 0) {
        for (int i = 0; i < n; i++) gc_stack_scan_claimed(claimed[i]);
        gc_scan();
    }

    gc.cycle++;
    /*
     * R2: zero the counters inside the stopped region; from here new
     * allocations accumulate into count and the sweep accumulates survivors
     * into nr_normal, per block, atomically (no end-of-sweep overwrite)
     */
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    gc_wb_force_full_reset();

#ifndef NDEBUG
    /* VERIFY (§11.1): audit the fixpoint before the world resumes */
    gc_verify_marked();
    /* snapshot bitmap (§11.3): snapshot-reachable must all be marked */
    gc_snapshot_check();
#endif
}

/* reset one span's allocated slots to white (FREE slots skipped) */
static void gc_reset_span(GCSpan *s)
{
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (GC_COLOR_GET(hdr) != 0) GC_COLOR_SET(hdr, GC_COLOR_WHITE);
    }
}

/* §9.1 step 2: reset every normal block to white; perm/root are never reset */
static void gc_reset_colors(void)
{
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        GCSpan *s;
        list_foreach(s, link, &c->partial) gc_reset_span(s);
        list_foreach(s, link, &c->full) gc_reset_span(s);
    }
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) {
        if (lg->hdr.age != 255) GC_COLOR_SET(&lg->hdr, GC_COLOR_WHITE);
    }
}

/*
 * §9.1 full fallback (world stopped at STW-2): discard all barrier records and
 * the gray deque, reset normal blocks to white, then run the complete STW mark &
 * sweep, re-judging the whole graph including this cycle's black allocations.
 */
static void gc_cms_fallback_full(void)
{
#ifndef NDEBUG
    /*
     * Precondition: the caller flushed every mcache at STW-2 before choosing
     * the fallback. A span still held in cur[] is invisible to gc_reset_colors
     * and gc_sweep_small, which walk only the central partial/full lists.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
        ASSERT(list_empty(&mc->large_births));
    }
#endif

    WBCache *wb;
    while ((wb = gc_wb_take_filled())) gc_wb_return(wb);
    for (int i = 0; i < kl_p_count(); i++) {
        WBCache *cur = kl_p_at(i)->wb;
        if (cur) cur->n = 0;
    }
    while (wsdq_pop(&gc.gray_dq)) {
        /* discard, expand nothing */
    }
#ifndef NDEBUG
    /* the re-mark starts from current roots: snapshot garbage may stay white */
    gc_snapshot_discard();
#endif
    gc_reset_colors();
    gc_wb_force_full_reset();

    gc_switch(GC_FULL);
    gc_mark_roots();
    gc_scan();
#ifndef NDEBUG
    /* VERIFY the re-mark too (§9.1 step 4), before the sweep */
    gc_verify_marked();
#endif
    gc.cycle++;
    /* R2: zero before the sweep accumulates survivors, world stopped here */
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    gc_sweep();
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

/*
 * the minimum trigger grows with P: each P may hold up to
 * NUM_CLASSES * SPAN_SIZE = 2MB unsettled, so a collection must not fire
 * before that is covered
 */
static size_t gc_min_trigger(void)
{
    size_t min = (size_t)kl_p_count() * ((size_t)2 << 20);
    if (min < GC_MIN_TRIGGER) min = GC_MIN_TRIGGER;
    return min;
}

/*
 * headroom below max_size reserved for the full-GC valve: the fixed ratio
 * share of max (100 - GC_MAJOR_PERCENT), floored at min_trigger so a small
 * heap still leaves room for a concurrent cycle to finish (§9.1)
 */
static size_t gc_major_headroom(void)
{
    size_t headroom = gc.max_size / 100 * (size_t)(100 - GC_MAJOR_PERCENT);
    size_t min = gc_min_trigger();
    if (headroom < min) headroom = min;
    return headroom;
}

/*
 * the full-GC valve position: max_size - headroom; a heap too small to hold
 * the headroom puts the valve at max_size itself (the hard cap takes over)
 */
static size_t gc_major_base(void)
{
    size_t headroom = gc_major_headroom();
    if (headroom >= gc.max_size) return gc.max_size;
    return gc.max_size - headroom;
}

/*
 * Shared post-collection accounting: recompute the trigger(s), release empty
 * spans, accumulate stats and fire the collect hook. Both modes grow the minor
 * trigger over live (GOGC-style); cms additionally caps it at the full-GC
 * valve (major_base) and repositions the valve with anti-thrash (§9.1).
 * live/100 first keeps the product far from overflow.
 */
static size_t gc_post_collect(double start, double roots_ms, double scan_ms, double sweep_ms)
{
    size_t min_trigger = gc_min_trigger();
    size_t live = gc.stats.last.alive_size + gc.stats.last.old_size;

    size_t next = live + live / 100 * (size_t)gc.minor_percent;
    if (next < min_trigger) next = min_trigger;

    if (gc.mode == GC_MODE_CMS) {
        /*
         * the minor trigger must stay below the valve so a concurrent cycle
         * always starts before the pressure point. Anti-thrash: when live
         * itself nears the valve, defer the valve to the hard cap (warn once
         * per transition); a later collection with live dropped restores it
         */
        size_t base = gc_major_base();
        if (next > base) next = base;

        if (live + gc_major_headroom() / 2 > base) {
            if (CNT_GET(gc.major_trigger) != gc.max_size) {
                log_warn("gc: live %zu nears the full-GC valve %zu, deferring to max %zu", live,
                         base, gc.max_size);
            }
            CNT_SET(gc.major_trigger, gc.max_size);
        } else {
            CNT_SET(gc.major_trigger, base);
        }
    } else {
        if (next > gc.max_size) next = gc.max_size;
    }
    CNT_SET(gc.minor_trigger, next);

    /*
     * give back empty spans beyond the retention floor to the OS; released
     * spans read as zero and are reused only after the ready ones.
     *
     * gh-155: the floor scales with the heap cap (max_size/16) on top of the
     * 4MB minimum. A high-churn workload (str_concat) whose live-based trigger
     * is tiny would otherwise DONTNEED its empty spans every cycle and re-fault
     * them on reuse, a page-fault storm that dwarfs the collection itself.
     * Retaining a cap-proportional pool keeps the hot spans mapped; small caps
     * (pressure tests) keep the 4MB floor and release as before.
     */
    size_t keep = next / 4;
    size_t floor = gc.max_size / 16;
    if (floor < GC_EMPTY_KEEP_MIN) floor = GC_EMPTY_KEEP_MIN;
    if (keep < floor) keep = floor;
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
    /* cms pause sums (0 in stw mode), read from this cycle's record (5.0) */
    gc.stats.stw1_ms += gc.stats.last.stw1_ms;
    gc.stats.stw2_ms += gc.stats.last.stw2_ms;

    if (gc.hooks.on_collect) gc.hooks.on_collect(&gc.stats);
    return gc.stats.last.freed;
}

/*
 * one collection: on the GC thread with the world stopped (several P),
 * or on the calling thread which is the whole world (single P)
 */
static size_t _do_collect(void)
{
    ASSERT(GC_STATE_GET() == GC_DONE);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    double start = gc_now_ms();

    /* every mutator is stopped: take back their spans before marking */
    gc_flush_mcaches();

    /*
     * stw runs the whole flow under GC_FULL; the cms concurrent phases
     * (MARK_ROOTS/CO_MARK/REMARK/CO_SWEEP) live in gc_cms_collect
     */
    gc_switch(GC_FULL);

    /* roots, scan and sweep timed separately, see issue-164 step 1 */
    double t = gc_now_ms();
    gc_mark_roots();
    double roots_ms = gc_now_ms() - t;

    t = gc_now_ms();
    gc_scan();
    double scan_ms = gc_now_ms() - t;

    /*
     * advance the cycle before sweeping so swept spans/large carry the new
     * epoch, matching the cms Remark->CO_SWEEP ordering (M5)
     */
    gc.cycle++;

    /* R2: zero before the sweep accumulates survivors, world stopped here */
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);

    t = gc_now_ms();
    gc_sweep();
    double sweep_ms = gc_now_ms() - t;

    gc_switch(GC_DONE);

    gc.stats.last.roots_ms = roots_ms;
    gc.stats.last.scan_ms = scan_ms;
    gc.stats.last.sweep_ms = sweep_ms;

#ifndef NDEBUG
    /* the sweep returned every span, no P holds one any more */
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
        ASSERT(list_empty(&mc->large_births));
    }
#endif

    return gc_post_collect(start, roots_ms, scan_ms, sweep_ms);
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

/*
 * One cms cycle on the GC thread (§2): STW-1 snapshot -> concurrent CO_MARK ->
 * STW-2 Remark -> concurrent CO_SWEEP (take-away small sweep, §7.1) -> tail
 * (retune/stats) -> DONE, no third STW. The large sweep runs concurrently in
 * CO_SWEEP too (gc_co_sweep_large, §7.3). force_full or over-max pressure at
 * STW-2 falls back to a complete STW mark & sweep (§9.1). Phase publishes
 * precede each resume.
 */
static size_t gc_cms_collect(void)
{
    ASSERT(GC_STATE_GET() == GC_DONE);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    double start = gc_now_ms();

    /* STW-1: snapshot roots + running ks stacks */
    double p1 = gc_now_ms();
    gc_stop_world();
    gc_wait_stopped(kl_p_count());
    gc_switch(GC_MARK_ROOTS);
    gc_flush_mcaches();
    gc.snap_epoch = gc.cycle + 1;

    double t = gc_now_ms();
    gc_mark_roots_cms();
    double roots_ms = gc_now_ms() - t;

#ifndef NDEBUG
    /* snapshot bitmap (§11.3): build while the world is still stopped */
    gc_snapshot_build();
#endif

    gc_switch(GC_CO_MARK); /* publish before resuming the world */
    gc_start_world();
    /* pause as the mutators see it: stop handshake through resume (5.0) */
    gc.stats.last.stw1_ms = gc_now_ms() - p1;

    /* CO_MARK: concurrent mark while mutators run */
    t = gc_now_ms();
    gc_co_mark();
    double scan_ms = gc_now_ms() - t;

    /* STW-2: remark, then the full fallback or the CO_SWEEP publish */
    double p2 = gc_now_ms();
    gc_stop_world();
    gc_wait_stopped(kl_p_count());
    gc_switch(GC_REMARK);
    gc_flush_mcaches();

    double t2 = gc_now_ms();
    int fallback = gc_wb_force_full_get();
    if (!fallback && CNT_GET(gc.used_size) > gc.max_size) fallback = 1;
    if (fallback) {
        /*
         * Classify before fallback_full resets the flags (5.0): buffer
         * exhaustion wins over pressure when both are pending, it is the
         * rarer and more actionable cause.
         */
        if (gc_wb_buffer_fault_get()) {
            gc.stats.last.fallback = 2;
            gc.stats.buffer_fallbacks++;
        } else {
            gc.stats.last.fallback = 1;
            gc.stats.pressure_fallbacks++;
        }

        gc_cms_fallback_full();
        double sweep_ms = gc_now_ms() - t2;

#ifndef NDEBUG
        /* B3: the sweep returned every span, the world is still stopped */
        for (int i = 0; i < kl_p_count(); i++) {
            MCache *mc = &kl_p_at(i)->mc;
            for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
            ASSERT(list_empty(&mc->large_births));
        }
#endif

        gc_switch(GC_DONE);
        gc_start_world();
        gc.stats.last.stw2_ms = gc_now_ms() - p2;

        gc.stats.last.roots_ms = roots_ms;
        gc.stats.last.scan_ms = scan_ms;
        gc.stats.last.sweep_ms = sweep_ms;
        return gc_post_collect(start, roots_ms, scan_ms, sweep_ms);
    }

    gc_remark();
    double sweep_ms = gc_now_ms() - t2;

#ifndef NDEBUG
    /*
     * B3 at Remark end, before CO_SWEEP resumes the world: STW-2 flushed
     * every cur[] and no mutator runs until gc_start_world, so the invariant
     * holds exactly here. After the resume a mutator may refill mc->cur[sc]
     * at its first allocation, racing any later walk.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        MCache *mc = &kl_p_at(i)->mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) ASSERT(mc->cur[sc] == NULL);
        ASSERT(list_empty(&mc->large_births));
    }
#endif

    gc_switch(GC_CO_SWEEP); /* publish before resuming the world */
    gc_start_world();
    gc.stats.last.stw2_ms = gc_now_ms() - p2;

    /* CO_SWEEP: take-away concurrent sweep (spans + large) while mutators run */
    t = gc_now_ms();
    gc_co_sweep();
    sweep_ms += gc_now_ms() - t;

    gc.stats.last.roots_ms = roots_ms;
    gc.stats.last.scan_ms = scan_ms;
    gc.stats.last.sweep_ms = sweep_ms;

    /* tail (§7.4): live is final, retune/stats with mutators running */
    size_t freed = gc_post_collect(start, roots_ms, scan_ms, sweep_ms);
    gc_switch(GC_DONE);
    return freed;
}

static void *gc_thread_main(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&gc.lock);
    for (;;) {
        while (gc.done == gc.requests && !gc.quit) pthread_cond_wait(&gc.cond, &gc.lock);
        if (gc.quit) break;
        uint64_t target = gc.requests;
        pthread_mutex_unlock(&gc.lock);

        if (gc.mode == GC_MODE_CMS) {
            /* cms drives its own STW-1/STW-2 pauses around concurrent mark */
            gc_cms_collect();
        } else {
            /* one mutator per P, each stops at its next safepoint */
            gc_stop_world();
            gc_wait_stopped(kl_p_count());
            _do_collect();
            gc_start_world();
        }

        pthread_mutex_lock(&gc.lock);
        /* snapshot freed with done: the next cycle may memset stats.last (R-B) */
        gc.done_freed = gc.stats.last.freed;
        gc.done = target;
        pthread_cond_broadcast(&gc.done_cond);
    }
    pthread_mutex_unlock(&gc.lock);
    return NULL;
}

size_t gc_collect(void)
{
    /*
     * stw with one P: M is one per P, so the caller is the only mutator, the
     * whole world; collect on this thread, no tickets and no stop-the-world
     * handshake. cms always uses the GC thread (even single P, §2.1), so it
     * takes the ticket path below. Concurrent calls from threads without a P
     * are not supported here, see gc.h
     */
    if (gc.mode == GC_MODE_STW && kl_p_count() == 1) {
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

    /* the ticket's snapshot, not stats.last: a new cycle may have begun (R-B) */
    size_t freed = gc.done_freed;
    pthread_mutex_unlock(&gc.lock);

    /* poll without gc.lock held: a GC may already be running */
    kl_safepoint_poll();
    return freed;
}

/*
 * settle the calling P's local counters so a reader sees its recent small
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

    /*
     * minor trigger growth over live bytes: 100 (default) = 2x live, like
     * GOGC. cms starts a concurrent cycle at the minor trigger; stw's only
     * collection trigger uses the same knob
     */
    gc.minor_percent = GC_DEFAULT_PERCENT;
    const char *pct = getenv("KOALA_GC_PERCENT");
    if (pct) {
        char *end;
        errno = 0;
        unsigned long long n = strtoull(pct, &end, 10);
        if (errno || end == pct || *end || n > GC_MAX_PERCENT) {
            panic("gc: invalid KOALA_GC_PERCENT '%s'", pct);
        }
        gc.minor_percent = (int)n;
    }
    log_debug("gc: minor percent %d", gc.minor_percent);

    /* collector mode: stw by default, cms opts into concurrent mark & sweep */
    gc.mode = GC_MODE_STW;
    const char *mode = getenv("KOALA_GC_MODE");
    if (mode) {
        if (strcmp(mode, "stw") == 0) {
            gc.mode = GC_MODE_STW;
        } else if (strcmp(mode, "cms") == 0) {
            gc.mode = GC_MODE_CMS;
        } else {
            panic("gc: invalid KOALA_GC_MODE '%s' (stw|cms)", mode);
        }
    }
    if (gc.mode == GC_MODE_CMS) {
        log_debug("gc: mode cms");
    } else {
        log_debug("gc: mode stw");
    }

    /* stw keeps the gate open (no startup window); cms opens it in gc_ready */
    gc.gate_open = 0;
    if (gc.mode == GC_MODE_STW) gc.gate_open = 1;
    gc.stopped = 0;
    gc.cycle = 0;

#ifndef NDEBUG
    /* debug audits: VERIFY always on, the snapshot bitmap opt-in until step 6 */
    gc.verifying = 0;
    gc.verify_parent = NULL;
    gc.snapshotting = 0;
    gc.snap_enabled = 0;
    gc.snap_active = 0;
#endif

    gc.nr_normal = 0;
    gc.nr_perm = 0;
    gc.perm_size = 0;
    gc.count = 0;
    gc.used_size = 0;
    /*
     * the valve is computed once here for both modes (stw never reads it, but
     * the field must not stay 0); the cms minor trigger stays below the valve
     */
    gc.major_trigger = gc_major_base();
    gc.minor_trigger = gc_min_trigger();
    if (gc.mode == GC_MODE_CMS) {
        if (gc.minor_trigger > gc.major_trigger) gc.minor_trigger = gc.major_trigger;
    } else {
        if (gc.minor_trigger > gc.max_size) gc.minor_trigger = gc.max_size;
    }
    memset(&gc.stats, 0, sizeof(gc.stats));

    init_list(&gc.large_list);
    init_list(&gc.perm_list);
    init_list(&gc.root_list);
    gc_span_heap_init(&gc.spans);
    wsdq_init(&gc.gray_dq, 1024);
    gc_wb_init();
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

void gc_ready(void)
{
    /* every mutator is ready (kl_m_start done): open the trigger gate */
    pthread_mutex_lock(&gc.lock);
    gc.gate_open = 1;
    pthread_mutex_unlock(&gc.lock);
}

static void gc_free_list(List *list)
{
    GCLarge *lg, *nxt;
    list_foreach_safe(lg, nxt, link, list) {
        gc_free(&lg->hdr);
    }
}

/*
 * Drain in-flight collection requests before the scheduler is torn down
 * (gh-151). An async cms kick may start a cycle just as the last
 * mutator finishes; that cycle still needs a stop-the-world handshake, but
 * koala_finalize's pthread_join never enters a safepoint, so gc_wait_stopped
 * would wait forever for a stopped count that never reaches the P count.
 * Called before kl_m_stop: idle/exited workers are still counted as stopped
 * and this thread joins them via kl_enter_safepoint, so the handshake
 * completes and the cycle finishes. Afterwards done == requests, and
 * gc_fini_fast's join finds the GC thread idle. No-op once gc_fini_fast ran.
 */
void gc_quiesce(void)
{
    if (gc.stopped) return;

    pthread_mutex_lock(&gc.lock);
    gc.gate_open = 0; /* no new trigger requests while draining */
    if (gc.done < gc.requests) {
        /* stopped while waiting: the GC thread counts this thread as stopped */
        kl_enter_safepoint();
        while (gc.done < gc.requests) pthread_cond_wait(&gc.done_cond, &gc.lock);
        leave_safepoint();
    }
    pthread_mutex_unlock(&gc.lock);
}

/*
 * Fast-exit teardown: stop the GC thread and finish safepoints, leaving the
 * whole heap to the OS (no per-object _free walk). Idempotent. gc_fini calls
 * this first and then walks the heap; the fast-exit exit path calls it alone
 */
void gc_fini_fast(void)
{
    if (gc.stopped) return;
    gc.stopped = 1;

    pthread_mutex_lock(&gc.lock);
    gc.gate_open = 0; /* permanently close the request gate */
    gc.quit = 1;
    pthread_cond_signal(&gc.cond);
    pthread_mutex_unlock(&gc.lock);
    pthread_join(gc.thread, NULL);

    /* the worker finished any in-flight cycle before exiting: idle now */
    ASSERT(GC_STATE_GET() == GC_DONE);
    safepoint_fini();
}

void gc_fini(void)
{
    gc_fini_fast();

    gc_flush_mcaches();

#ifndef NDEBUG
    /* drop any pending snapshot audit and release the traversal stack */
    gc_snapshot_discard();
    free(gc.snap_stack);
    gc.snap_stack = NULL;
    gc.snap_cap = 0;
    gc.snap_top = 0;
#endif

    /*
     * release the internals of every live small slot; the arenas are unmapped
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
                if (GC_COLOR_GET(hdr) == 0 || hdr->kind != GC_KIND_OBJECT) continue;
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

    /*
     * free each P's current barrier buffer; partial records are harmless at
     * exit (no final concurrent mark). The filled/pool queues go in gc_wb_fini.
     */
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        if (p->wb) {
            free(p->wb);
            p->wb = NULL;
        }
    }

    gc_wb_fini();

    gc.used_size = 0;
    gc.count = 0;
    gc.nr_normal = 0;
    gc.nr_perm = 0;
    gc.perm_size = 0;
}

#ifdef __cplusplus
}
#endif
