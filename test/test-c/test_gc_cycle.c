/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * CMS v1 step 9 (L4) white-box tests: 9.3 black allocation and 9.4 Remark
 * new-black force-scan (docs koala_gc_cms_v1.md §3.4 / §3.4.1). The test
 * drives the production phases, inspects headers and the P-local
 * NewBlackBuffers directly and ends every simulated cycle through the real
 * Remark (or force_full fallback), the independent VERIFY and the real
 * sweep; production carries no test hook.
 *
 * Phase simulation boundary: the test thread is the only running mutator and
 * the GC thread never collects during a simulated CMS phase. Allocation in a
 * simulated GC_CO_MARK goes through the real gc_alloc_* paths. Illegal calls
 * (no-P allocation / collection while collection is enabled, collection
 * before gc_ready / after gc_stop, STW allocation) run in forked children
 * that build their own collector and must abort (SIGABRT, caught in the
 * child and reported as a dedicated exit code).
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sched.h>
#include <stdatomic.h>
#include "co/co.h"
#include "safepoint.h"
#include "testhelp.h"

/* 10A.2-B observation hooks, defined before gc.c is included. Every access
 * is RELAXED: they only tell the driver that a thread reached a wait branch,
 * and must never create the happens-before the gate itself has to provide.
 * hk_tid names the observing thread (0 = driver). */
static _Thread_local int hk_tid;
#define MAX_HK 8 /* hk_tid range of the per-thread 10C.3 hooks */
static _Atomic int hk_leave_waits[4]; /* per thread: saw CLOSED, waiting */
static _Atomic int hk_close_waits;    /* GC side: not all stopped, waiting */
static _Atomic int hk_ticket_on;      /* arm the ticket pause for hk_tid 1 */
static _Atomic int hk_ticket_reached;
static _Atomic int hk_ticket_go;

static void hk_ticket(void)
{
    if (!atomic_load_explicit(&hk_ticket_on, memory_order_relaxed) || hk_tid != 1) return;
    atomic_store_explicit(&hk_ticket_reached, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&hk_ticket_go, memory_order_relaxed)) sched_yield();
}

#define GC_TEST_LEAVE_WAIT_HOOK() \
    atomic_fetch_add_explicit(&hk_leave_waits[hk_tid & 3], 1, memory_order_relaxed)
#define GC_TEST_CLOSE_WAIT_HOOK() \
    atomic_fetch_add_explicit(&hk_close_waits, 1, memory_order_relaxed)
#define GC_TEST_TICKET_UNLOCKED_HOOK() hk_ticket()

/* armed for one close: release the paused ticket waiter, then hold the gate
 * closed until it has observed CLOSED and waits */
static _Atomic int hk_closed_on;
/* 10C A4: armed for one close (STW-1): hold the gate closed until all three
 * mutators P1..P3 have observed CLOSED and wait to leave */
static _Atomic int hk_multi_on;

static void hk_closed(void)
{
    if (atomic_exchange_explicit(&hk_multi_on, 0, memory_order_relaxed)) {
        for (int i = 1; i <= 3; i++) {
            while (atomic_load_explicit(&hk_leave_waits[i], memory_order_relaxed) < 1)
                sched_yield();
        }
        return;
    }
    if (!atomic_exchange_explicit(&hk_closed_on, 0, memory_order_relaxed)) return;
    atomic_store_explicit(&hk_ticket_go, 1, memory_order_relaxed);
    while (atomic_load_explicit(&hk_leave_waits[1], memory_order_relaxed) < 1) sched_yield();
}

#define GC_TEST_CLOSED_HOOK() hk_closed()

/* armed: a requester that passed gc_collect_request's lock-free ready check
 * pauses there (before gc.lock) until the driver lets it go */
static _Atomic int hk_req_on;
static _Atomic int hk_req_reached;
static _Atomic int hk_req_go;

static void hk_request_ready(void)
{
    if (!atomic_load_explicit(&hk_req_on, memory_order_relaxed)) return;
    atomic_store_explicit(&hk_req_reached, 1, memory_order_relaxed);
    /* acquire: pairs with the driver's release, publishes hk_rej_* */
    while (!atomic_load_explicit(&hk_req_go, memory_order_acquire)) sched_yield();
}

#define GC_TEST_REQUEST_READY_HOOK() hk_request_ready()

/* P3-2: the quiesced refusal branch, gc.lock held, before the panic. Checks
 * the state at the refusal itself; a mismatch exits with a non-abort code,
 * so dies_with fails instead of matching the panic text. Never blocks. */
static _Atomic int hk_rej_on;
static uint64_t hk_rej_reqs, hk_rej_done;
static size_t hk_rej_cycles, hk_rej_cms;

static void hk_reject(void);
#define GC_TEST_REJECT_HOOK() hk_reject()

/* armed: the GC thread, after STW-1 resumed the world in GC_CO_MARK, waits
 * until a mutator has done real work inside that window (relaxed only) */
static _Atomic int hk_comark_on;
static _Atomic int hk_comark_reached;
static _Atomic int hk_comark_go;

/* 10C.3: bodies after the gc.c include (they read gc.requests under gc.lock;
 * the lock is only taken briefly, never held while waiting) */
static _Atomic int hk_need_reqs; /* >0: GC waits in CO_MARK for this many requests */
static void hk_reqs_wait(void);

/* per hk_tid: pause before gc_consume_result, gc.lock dropped while paused */
static _Atomic int hk_pre_on[MAX_HK];
static _Atomic int hk_pre_reached[MAX_HK];
static _Atomic int hk_pre_go[MAX_HK];
static void hk_preconsume(void);
#define GC_TEST_PRECONSUME_HOOK() hk_preconsume()

/* one-shot: GC thread pauses after the world resumed, before publishing */
static _Atomic int hk_pub_on;
static _Atomic int hk_pub_reached;
static _Atomic int hk_pub_need;      /* wait until gc.requests reaches it */
static uint64_t hk_pub_cutoff, hk_pub_done, hk_pub_reqs; /* seen at the pause */
static void hk_publish(void);
#define GC_TEST_PUBLISH_HOOK() hk_publish()

/* one-shot, right after gc_publish_batch with gc.lock held: record only */
static _Atomic int hk_pubd_on;
static uint64_t hk_pubd_done, hk_pubd_cutoff, hk_pubd_reqs, hk_pubd_t1;
static size_t hk_pubd_f1;
static void hk_published(void);
#define GC_TEST_PUBLISHED_HOOK() hk_published()

/* 10C.5 F1/F3: fallback branch observation, GC thread inside STW-2, record
 * only (never blocks, gc.lock not held). Stage 0: after gc_flush_mcaches and
 * the fallback decision, before VERIFY / any reset; stage 1: after the full
 * re-mark, before the sweep. */
static int hk_fb_calls[2];
static int hk_fb_mc_empty; /* stage 0: every mc.cur[] NULL */
static int hk_fb_clean;    /* stage 1: gray / filled / WB / NB all empty */
static void hk_fallback(int stage);
#define GC_TEST_FALLBACK_HOOK(stage) hk_fallback(stage)

/* snapshot taken by the GC thread (under gc.lock) once hk_need_reqs exist */
static uint64_t hk_snap_tickets[MAX_HK];
static uint64_t hk_snap_done;
static uint32_t hk_snap_word;

static void hk_comark(void)
{
    if (!atomic_load_explicit(&hk_comark_on, memory_order_relaxed)) {
        hk_reqs_wait();
        return;
    }
    atomic_store_explicit(&hk_comark_reached, 1, memory_order_relaxed);
    hk_reqs_wait(); /* after reached: requesters may wait for it */
    while (!atomic_load_explicit(&hk_comark_go, memory_order_relaxed)) sched_yield();
}

#define GC_TEST_COMARK_HOOK() hk_comark()

/* armed: the GC thread, right after requesting STW-2 and before waiting for
 * the mutators to stop, waits until a still-running mutator has done its
 * last writes inside that window (relaxed only) */
static _Atomic int hk_stw2_on;
static _Atomic int hk_stw2_reached;
static _Atomic int hk_stw2_go;

static void hk_stw2(void)
{
    if (!atomic_load_explicit(&hk_stw2_on, memory_order_relaxed)) return;
    atomic_store_explicit(&hk_stw2_reached, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&hk_stw2_go, memory_order_relaxed)) sched_yield();
}

#define GC_TEST_STW2_HOOK() hk_stw2()

/* armed: the GC thread, in gc_co_mark right after marking one consumed
 * filled buffer, records the target colors and waits until a still-running
 * mutator acknowledges -- the concurrent consumption overlaps the mutator */
#define HK_TARGETS 8
static void *hk_targets[HK_TARGETS];
static _Atomic int hk_consumed_on;
static _Atomic int hk_consumed;
static _Atomic int hk_consumed_gray;
static _Atomic int hk_consumed_ack;
static _Atomic int hk_consumed_calls; /* filled buffers consumed while armed */

/* body after the gc.c include: it needs GCHeader and the colors */
static void hk_consumed_fn(void);

#define GC_TEST_CONSUMED_HOOK(b) ((void)(b), hk_consumed_fn())

/* gcwb.c fault injection (GC_WB_TEST_FAIL, this target only) */
extern _Atomic int gc_wb_test_fail_alloc;
/* gcnb.c fault injection (GC_NB_TEST_FAIL, this target only) */
extern _Atomic int gc_nb_test_fail_alloc;
/* called right before the real force_full store on each failure branch */
extern void (*gc_wb_test_fail_hook)(void);
extern void (*gc_nb_test_fail_hook)(void);

static int hk_get(_Atomic int *a) { return atomic_load_explicit(a, memory_order_relaxed); }

static void hk_wait_ge(_Atomic int *a, int v)
{
    while (hk_get(a) < v) sched_yield();
}

/* white-box: gcverify.c includes gc.c (gc_switch, gc_remark, the gc heap,
 * Processor.nb) and adds the independent STW VERIFY (the test_gc_mark.c
 * precedent) */
#include "gcverify.c"

typedef struct _Node {
    OBJECT_HEAD
    Object *left;
    Object *right;
} Node;

static void node_mark(Object *self)
{
    Node *n = (Node *)self;
    gc_mark(n->left);
    gc_mark(n->right);
}

/* gc.c references type_type; typeobj.c is not linked into this test */
TypeObject type_type;

static TypeObject node_type = {
    .name = "Node",
    ._mark = node_mark,
};

#define MAX_PROCS 8     /* storage capacity of the simulated P array */
#define DEFAULT_PROCS 2 /* default participants, the historical setup */
static Processor procs[MAX_PROCS];
static _Thread_local int proc_id;
static _Thread_local int no_p; /* 1: this thread has no P */
static _Thread_local ThreadState tls;

ThreadState *kl_m_current(void)
{
    if (no_p) {
        tls.p = NULL;
    } else {
        tls.p = &procs[proc_id];
    }
    return &tls;
}

/* mutators the GC thread waits for: only the test thread runs, so a real
 * collection needs 1; both P get their buffers from gc_ready / gc_fini */
static int nmutators = DEFAULT_PROCS;

int kl_p_count(void) { return nmutators; }
Processor *kl_p_at(int id) { return &procs[id]; }
void kl_p_mark(void (*mark)(void *)) { (void)mark; }

#define LARGE 4096 /* > GC_SMALL_MAX */

static void hk_consumed_fn(void)
{
    if (!atomic_load_explicit(&hk_consumed_on, memory_order_relaxed)) return;
    atomic_fetch_add_explicit(&hk_consumed_calls, 1, memory_order_relaxed);
    if (atomic_exchange_explicit(&hk_consumed, 1, memory_order_acq_rel)) return;
    int gray = 0;
    for (int i = 0; i < HK_TARGETS; i++) {
        if (GC_HEADER(hk_targets[i])->color == GC_COLOR_GRAY) gray++;
    }
    atomic_store_explicit(&hk_consumed_gray, gray, memory_order_release);
    while (!atomic_load_explicit(&hk_consumed_ack, memory_order_acquire)) sched_yield();
}

static int color_of(void *p) { return GC_HEADER(p)->color; }

static uint64_t gc_requests_locked(void)
{
    pthread_mutex_lock(&gc.lock);
    uint64_t r = gc.requests;
    pthread_mutex_unlock(&gc.lock);
    return r;
}

static void hk_reqs_wait(void)
{
    int need = atomic_load_explicit(&hk_need_reqs, memory_order_relaxed);
    if (need <= 0) return;
    while (gc_requests_locked() < (uint64_t)need) sched_yield();
    pthread_mutex_lock(&gc.lock);
    for (int i = 0; i < kl_p_count(); i++) hk_snap_tickets[i] = procs[i].gc_request.ticket;
    hk_snap_done = gc.done;
    hk_snap_word = atomic_load(&gc.nstopped);
    pthread_mutex_unlock(&gc.lock);
}

/* every participant holds a distinct live ticket, none published yet */
static int hk_snap_ok(int n)
{
    if (hk_snap_done != 0 || hk_snap_word != (uint32_t)n) return 0;
    for (int i = 0; i < n; i++) {
        if (hk_snap_tickets[i] == 0 || hk_snap_tickets[i] > (uint64_t)n) return 0;
        for (int j = 0; j < i; j++) {
            if (hk_snap_tickets[i] == hk_snap_tickets[j]) return 0;
        }
    }
    return 1;
}

static int hk_index(void)
{
    if (hk_tid < 0 || hk_tid >= MAX_HK) abort();
    return hk_tid;
}

/* called with gc.lock held: drop it for the pause, retake it after */
static void hk_preconsume(void)
{
    int t = hk_index();
    if (!atomic_load_explicit(&hk_pre_on[t], memory_order_relaxed)) return;
    pthread_mutex_unlock(&gc.lock);
    atomic_store_explicit(&hk_pre_reached[t], 1, memory_order_relaxed);
    while (!atomic_load_explicit(&hk_pre_go[t], memory_order_relaxed)) sched_yield();
    pthread_mutex_lock(&gc.lock);
}

static void hk_publish(void)
{
    if (!atomic_exchange_explicit(&hk_pub_on, 0, memory_order_relaxed)) return;
    int need = atomic_load_explicit(&hk_pub_need, memory_order_relaxed);
    atomic_store_explicit(&hk_pub_reached, 1, memory_order_relaxed);
    while (gc_requests_locked() < (uint64_t)need) sched_yield();
    pthread_mutex_lock(&gc.lock);
    hk_pub_cutoff = gc.cutoff;
    hk_pub_done = gc.done;
    hk_pub_reqs = gc.requests;
    pthread_mutex_unlock(&gc.lock);
}

static void hk_published(void)
{
    if (!atomic_exchange_explicit(&hk_pubd_on, 0, memory_order_relaxed)) return;
    hk_pubd_done = gc.done;
    hk_pubd_cutoff = gc.cutoff;
    hk_pubd_reqs = gc.requests;
    hk_pubd_t1 = procs[1].gc_request.ticket;
    hk_pubd_f1 = procs[1].gc_request.freed;
}

static void hk_fallback(int stage)
{
    if (stage == 0) {
        int empty = 1;
        for (int i = 0; i < kl_p_count(); i++) {
            for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
                if (procs[i].mc.cur[sc]) empty = 0;
            }
        }
        hk_fb_mc_empty = empty;
        hk_fb_calls[0]++;
        return;
    }
    int ok = wsdq_size(&gc.gray_dq) == 0 && !gc.wbq.filled_head;
    for (int i = 0; i < kl_p_count(); i++) {
        if (procs[i].wb && procs[i].wb->count) ok = 0;
        if (procs[i].nb && gc_nb_count(procs[i].nb)) ok = 0;
    }
    hk_fb_clean = ok;
    hk_fb_calls[1]++;
}

/* set by hk_reject on the refusing thread right before its panic; read by
 * that same thread's SIGABRT handler (R3 hit proof) */
static volatile sig_atomic_t hk_rej_hit;

static void hk_reject(void)
{
    if (!atomic_load_explicit(&hk_rej_on, memory_order_relaxed)) return;
    if (gc.requests != hk_rej_reqs || gc.done != hk_rej_done) _exit(98);
    if (gc.pressure_pending || procs[0].gc_request.ticket) _exit(98);
    if (gc.stats.collections != hk_rej_cycles || gc.stats.cms_cycles != hk_rej_cms) _exit(98);
    hk_rej_hit = 1;
}

_Static_assert(MAX_HK == MAX_PROCS, "hook slots must match the P array");
static GCHeader *hdr_of(void *p) { return GC_HEADER(p); }

static Node *new_node(int size)
{
    Node *n = gc_alloc(size);
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

static Node *new_perm_node(int root)
{
    Node *n = gc_alloc_perm(sizeof(Node), root);
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

/* records of P `pid`'s NewBlackBuffer */
static size_t nb_count(int pid) { return gc_nb_count(procs[pid].nb); }

static void *nb_at(int pid, size_t i)
{
    for (NBChunk *c = procs[pid].nb->head; c; c = c->next) {
        if (i < (size_t)c->count) return c->entries[i];
        i -= (size_t)c->count;
    }
    return NULL;
}

static int nb_chunks(int pid)
{
    int n = 0;
    for (NBChunk *c = procs[pid].nb->head; c; c = c->next) n++;
    return n;
}

/* the permanent root set: a perm root block whose slots hold any GC block */
#define NR_ROOTS 8
typedef struct _RootSet {
    OBJECT_HEAD
    void *slot[NR_ROOTS];
} RootSet;

static void rootset_mark(Object *self)
{
    RootSet *r = (RootSet *)self;
    for (int i = 0; i < NR_ROOTS; i++) gc_mark(r->slot[i]);
}

static TypeObject rootset_type = {
    .name = "RootSet",
    ._mark = rootset_mark,
};

static RootSet *rs;

static void clear_roots(void) { memset(rs->slot, 0, sizeof(rs->slot)); }

/* free tracking by pointer (the GC on_free hook), never reads a freed slot */
#define WATCH_MAX 512
static void *watched[WATCH_MAX];
static int watched_freed[WATCH_MAX];
static int nwatched;

static void watch_reset(void) { nwatched = 0; }

/* Record IDs distinguish allocation lifetimes until the next watch_reset(). */
static int watch_id(void *p)
{
    ASSERT(nwatched < WATCH_MAX);
    int id = nwatched++;
    watched[id] = p;
    watched_freed[id] = 0;
    return id;
}

static void *watch(void *p)
{
    watch_id(p);
    return p;
}

/* The allocator reuses a freed slot (LIFO freelist), so one address may name
 * several objects over time. Each watch() opens a new record; the newest
 * record for an address is the live object at that address, so both the
 * query and the free hook resolve to the newest one, never an older,
 * already-freed lifetime. */
static int watch_newest(void *p)
{
    for (int i = nwatched - 1; i >= 0; i--) {
        if (watched[i] == p) return i;
    }
    return -1;
}

static int was_freed(void *p)
{
    int i = watch_newest(p);
    if (i < 0) return -1;
    return watched_freed[i];
}

static int nr_watched_freed(void)
{
    int n = 0;
    for (int i = 0; i < nwatched; i++) n += watched_freed[i];
    return n;
}

static void on_free(void *ptr, int kind, size_t size)
{
    (void)kind;
    (void)size;
    int i = watch_newest(ptr);
    if (i >= 0) watched_freed[i] = 1;
}

/* start time of the running simulated cycle (gc_cms_begin's return) */
static double cycle_start;

/* STW-1 of a simulated cycle: the production gc_cms_begin (cycle init,
 * flush, Initial Mark) leaves the world in GC_CO_MARK for black allocation */
static GCStats before_cycle;
static void begin_cycle(void)
{
    before_cycle = gc.stats;
    cycle_start = gc_cms_begin();
}

static GCVerifyStats vst; /* VERIFY result of the last cycle */

/* run the independent VERIFY on the completed closure and prove it is side
 * effect free: scan stats, gray queue, every P's NewBlackBuffer, phase and
 * force_full are compared before / after. Checked on every call, so no cycle
 * can hide a VERIFY side effect behind a later one. */
static void verify_checked(void)
{
    size_t scanned = gc.stats.last.scanned;
    int64_t gray = wsdq_size(&gc.gray_dq);
    size_t nb0 = nb_count(0);
    size_t nb1 = nb_count(1);
    GCState phase = gc_phase();
    int ff = atomic_load_explicit(&gc.force_full, memory_order_acquire);
    gc_verify(&vst);
    test_cond("verify: no side effect",
              gc.stats.last.scanned == scanned && gray == 0 && wsdq_size(&gc.gray_dq) == 0 &&
                  nb0 == 0 && nb1 == 0 && nb_count(0) == 0 && nb_count(1) == 0 &&
                  gc_phase() == phase &&
                  atomic_load_explicit(&gc.force_full, memory_order_acquire) == ff);
}

static int last_fallback;   /* 1: the last cycle took the force_full path */
static GCState mark_phase;  /* phase gc_cms_finish_mark left the world in */

/* STW-2 + tail of a simulated cycle through the production code:
 * gc_cms_finish_mark (flush, final force_full check, Remark or fallback),
 * the independent VERIFY on the completed (or re-marked) closure, then
 * gc_cms_finish (one sweep, one finalize, clear force_full, GC_DONE). */
static int mcaches_empty(void);
static int cycle_clean(void);

static void end_cycle(void)
{
    last_fallback = gc_cms_finish_mark();
    mark_phase = gc_phase();
    /* VERIFY flushes caches itself, so check production's flush first. */
    test_cond("STW-2: all P caches empty before VERIFY", mcaches_empty());
    verify_checked();
    size_t freed = gc_cms_finish(cycle_start);
    const GCCycleStats *last = &gc.stats.last;
    test_cond("finish: heap totals match survivors",
              CNT_GET(gc.used_size) == last->alive_size + last->old_size + gc.perm_size &&
                  CNT_GET(gc.nr_normal) == last->alive + last->old);
    test_cond("finish: one cycle and exact cumulative free counts",
              gc.stats.collections == before_cycle.collections + 1 &&
                  gc.stats.collected == before_cycle.collected + last->freed &&
                  gc.stats.collected_size == before_cycle.collected_size + last->freed_size);
    test_cond("finish: returns this cycle's freed count", freed == last->freed);
    test_cond("finish: queues and local buffers empty", cycle_clean());
}

/* no CMS state left behind by a finished cycle */
static int cycle_clean(void)
{
    if (gc.wbq.filled_head || gc.wbq.filled_tail) return 0;
    for (int i = 0; i < kl_p_count(); i++) {
        Processor *p = kl_p_at(i);
        if (!p->wb || p->wb->count != 0) return 0;
        if (!p->nb || p->nb->head || p->nb->tail) return 0;
    }
    return wsdq_size(&gc.gray_dq) == 0 && gc_phase() == GC_DONE &&
           atomic_load_explicit(&gc.force_full, memory_order_acquire) == 0;
}

/* blocks expanded by the last cycle (roots are traced, never counted) */
static size_t scanned(void) { return gc.stats.last.scanned; }

/* ---- allocation color and registration by phase / kind ---- */

static void test_done_white(void)
{
    Node *s = new_node(sizeof(Node));
    Node *l = new_node(LARGE);
    TValue *v = gc_alloc_values(4);
    void *b = gc_alloc_bytes(LARGE);
    test_cond("done: small / large object white",
              color_of(s) == GC_COLOR_WHITE && color_of(l) == GC_COLOR_WHITE);
    test_cond("done: values / bytes white",
              color_of(v) == GC_COLOR_WHITE && color_of(b) == GC_COLOR_WHITE);
    test_cond("done: small flag only on small",
              hdr_of(s)->flags == GC_F_SMALL && (hdr_of(l)->flags & GC_F_SMALL) == 0);
    test_cond("done: nothing registered", nb_count(0) == 0 && nb_count(1) == 0);
}

static void test_comark_black(void)
{
    begin_cycle();
    Node *s = new_node(sizeof(Node));
    Node *l = new_node(LARGE);
    TValue *vs = gc_alloc_values(4);
    TValue *vl = gc_alloc_values(LARGE / (int)sizeof(TValue));
    void *bs = gc_alloc_bytes(16);
    void *bl = gc_alloc_bytes(LARGE);

    test_cond("comark: small / large object black",
              color_of(s) == GC_COLOR_BLACK && color_of(l) == GC_COLOR_BLACK);
    test_cond("comark: small / large values black",
              color_of(vs) == GC_COLOR_BLACK && color_of(vl) == GC_COLOR_BLACK);
    test_cond("comark: small / large bytes black",
              color_of(bs) == GC_COLOR_BLACK && color_of(bl) == GC_COLOR_BLACK);
    test_cond("comark: kinds kept", hdr_of(vs)->kind == GC_KIND_VALUES &&
                                        hdr_of(bl)->kind == GC_KIND_BYTES &&
                                        hdr_of(l)->kind == GC_KIND_OBJECT);
    test_cond("comark: age 0, small flag only on small",
              hdr_of(s)->age == 0 && hdr_of(l)->age == 0 && hdr_of(s)->flags == GC_F_SMALL &&
                  (hdr_of(l)->flags & GC_F_SMALL) == 0);
    /* OBJECT / VALUES registered in allocation order, BYTES not */
    test_cond("comark: 4 records, bytes skipped", nb_count(0) == 4 && nb_count(1) == 0);
    test_cond("comark: registration order", nb_at(0, 0) == s && nb_at(0, 1) == l &&
                                                nb_at(0, 2) == vs && nb_at(0, 3) == vl);
    end_cycle();
}

static void test_comark_perm(void)
{
    begin_cycle();
    Node *perm = new_perm_node(0);
    Node *root = new_perm_node(1);
    void *pb = gc_alloc_perm_bytes(16);
    TValue *pv = gc_alloc_perm_values(4);
    test_cond("comark perm: object / root white",
              color_of(perm) == GC_COLOR_WHITE && color_of(root) == GC_COLOR_WHITE);
    test_cond("comark perm: bytes / values white",
              color_of(pb) == GC_COLOR_WHITE && color_of(pv) == GC_COLOR_WHITE);
    test_cond("comark perm: age 255", hdr_of(perm)->age == 255 && hdr_of(pv)->age == 255);
    test_cond("comark perm: root flag",
              hdr_of(root)->flags == GC_F_ROOT && hdr_of(perm)->flags == 0);
    test_cond("comark perm: nothing registered", nb_count(0) == 0);
    /* the root stays on root_list: node_type is static and its NULL children
     * are safe for every later real collection */
    end_cycle();
}

/* ---- per-P isolation, chunk boundary, force_full, next-cycle reuse ---- */

static void test_multi_p(void)
{
    begin_cycle();
    Node *a = new_node(sizeof(Node));
    proc_id = 1;
    Node *b = new_node(sizeof(Node));
    Node *c = new_node(LARGE);
    proc_id = 0;
    test_cond("multi-p: each P registers its own",
              nb_count(0) == 1 && nb_count(1) == 2 && nb_at(0, 0) == a);
    test_cond("multi-p: p1 order", nb_at(1, 0) == b && nb_at(1, 1) == c);
    end_cycle();
}

static void test_chunk_boundary(void)
{
    begin_cycle();
    Node *first = NULL;
    Node *last = NULL;
    for (int i = 0; i < GC_NB_CAP + 1; i++) {
        last = new_node(sizeof(Node));
        if (!first) first = last;
    }
    test_cond("boundary: 257 records in 2 chunks",
              nb_count(0) == GC_NB_CAP + 1 && nb_chunks(0) == 2);
    test_cond("boundary: first / last in order",
              nb_at(0, 0) == first && nb_at(0, GC_NB_CAP) == last);
    end_cycle();
}

static void test_force_full(void)
{
    begin_cycle();
    Node *a = new_node(sizeof(Node));
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    Node *b = new_node(sizeof(Node));
    TValue *v = gc_alloc_values(LARGE / (int)sizeof(TValue));
    test_cond("force_full: still black",
              color_of(b) == GC_COLOR_BLACK && color_of(v) == GC_COLOR_BLACK);
    test_cond("force_full: registration stops", nb_count(0) == 1 && nb_at(0, 0) == a);
    end_cycle();

    /* the next cycle registers again from a clean buffer */
    begin_cycle();
    Node *c = new_node(sizeof(Node));
    test_cond("next cycle: registers again", nb_count(0) == 1 && nb_at(0, 0) == c);
    end_cycle();
}

/* ---- slow paths that really collect; the color is read afterwards ---- */
/* ---- 9.4: Remark force-scans new-black blocks to a fixpoint ---- */

/* an old (pre-cycle) white node reachable from nothing yet */
static Node *old_node(void) { return watch(new_node(sizeof(Node))); }

static void test_nb_object_values(void)
{
    watch_reset();
    clear_roots();
    Node *o1 = old_node();
    Node *o2 = old_node();
    Node *o3 = old_node();
    begin_cycle();
    /* new-black OBJECT -> old white; only a root (rescanned, skipped as
     * non-white) holds the parent: o1 is found only by the force-scan */
    Node *p = watch(new_node(sizeof(Node)));
    p->left = (Object *)o1;
    rs->slot[0] = p;
    /* new-black VALUES -> old white */
    TValue *v = watch(gc_alloc_values(2));
    v[1] = obj_value((Object *)o2);
    rs->slot[1] = v;
    /* new-black large OBJECT -> old white */
    Node *l = watch(new_node(LARGE));
    l->right = (Object *)o3;
    rs->slot[2] = l;
    end_cycle();
    test_cond("nb: object / values / large children survive",
              was_freed(o1) == 0 && was_freed(o2) == 0 && was_freed(o3) == 0);
    test_cond("nb: new-black parents survive", nr_watched_freed() == 0);
    /* 3 force-scanned records + their 3 old children */
    test_cond("nb: exactly 6 blocks scanned", scanned() == 6);
    test_cond("nb: cycle state clean", cycle_clean());

    /* next cycle: the same graph stays, then dropping the roots frees all */
    begin_cycle();
    end_cycle();
    test_cond("nb: rooted graph survives the next cycle", nr_watched_freed() == 0);
    clear_roots();
    begin_cycle();
    end_cycle();
    test_cond("nb: unrooted graph collected", nr_watched_freed() == 6);
}

static void test_nb_chain_fixpoint(void)
{
    watch_reset();
    clear_roots();
    Node *a = old_node();
    Node *b = old_node();
    Node *shared = old_node();
    a->left = (Object *)b; /* white chain: drained through gray_dq */
    begin_cycle();
    Node *parent = watch(new_node(sizeof(Node)));
    Node *child = watch(new_node(sizeof(Node)));
    parent->left = (Object *)child; /* new-black -> new-black */
    child->left = (Object *)a;      /* -> old white chain a -> b */
    /* a new-black cycle sharing one old node */
    Node *c1 = watch(new_node(sizeof(Node)));
    Node *c2 = watch(new_node(sizeof(Node)));
    c1->left = (Object *)c2;
    c2->left = (Object *)c1;
    c1->right = (Object *)shared;
    c2->right = (Object *)shared;
    rs->slot[0] = parent;
    rs->slot[1] = c1;
    end_cycle();
    test_cond("nb chain: new->new->old->old all survive", nr_watched_freed() == 0);
    test_cond("nb chain: white chain reached", was_freed(b) == 0);
    /* 4 records + a, b and the shared node grayed once */
    test_cond("nb chain: exactly 7 blocks scanned, shared once", scanned() == 7);
    test_cond("nb chain: cycle terminated, gray queue empty", cycle_clean());
    clear_roots();
}

static void test_nb_multi_p_chunks(void)
{
    watch_reset();
    clear_roots();
    enum { N0 = GC_NB_CAP + 4, N1 = 4 };
    Node *olds[N0 + N1];
    for (int i = 0; i < N0 + N1; i++) olds[i] = old_node();
    begin_cycle();
    /* a linked list of new-black nodes across two chunks on P0 and on P1,
     * each holding one old white node */
    Node *head = NULL;
    for (int i = 0; i < N0 + N1; i++) {
        if (i == N0) proc_id = 1;
        Node *n = new_node(sizeof(Node));
        n->left = (Object *)olds[i];
        n->right = (Object *)head;
        head = n;
    }
    proc_id = 0;
    test_cond("nb multi-p: P0 two chunks, P1 one",
              nb_count(0) == N0 && nb_chunks(0) == 2 && nb_count(1) == N1);
    rs->slot[0] = head;
    end_cycle();
    test_cond("nb multi-p: every record force-scanned", nr_watched_freed() == 0);
    test_cond("nb multi-p: 264 records + 264 children scanned", scanned() == 2 * (N0 + N1));
    test_cond("nb multi-p: all buffers drained", cycle_clean());
    clear_roots();
}

static void test_nb_bytes_floating(void)
{
    watch_reset();
    clear_roots();
    Node *o = old_node();
    begin_cycle();
    void *rb = watch(gc_alloc_bytes(32)); /* rooted BYTES: black, unregistered */
    void *fb = watch(gc_alloc_bytes(32)); /* unrooted BYTES: floating */
    Node *f = watch(new_node(sizeof(Node))); /* unrooted new-black -> old */
    f->left = (Object *)o;
    rs->slot[0] = rb;
    test_cond("nb floating: only the object registered", nb_count(0) == 1);
    end_cycle();
    test_cond("nb floating: everything kept this cycle", nr_watched_freed() == 0);
    /* fb, f and the child o it force-scanned: black but unreachable */
    test_cond("nb floating: VERIFY counts exactly 3 floating", vst.floating == 3);
    test_cond("nb floating: bytes not scanned (f + o only)", scanned() == 2);
    begin_cycle();
    end_cycle();
    test_cond("nb floating: next cycle has no floating garbage", vst.floating == 0);
    test_cond("nb floating: next cycle frees floating + its child",
              was_freed(fb) == 1 && was_freed(f) == 1 && was_freed(o) == 1);
    test_cond("nb floating: rooted bytes stays", was_freed(rb) == 0);
    clear_roots();
}

static void test_nb_force_full(void)
{
    watch_reset();
    clear_roots();
    Node *o = old_node();
    Node *o2 = old_node();
    Node *o3 = old_node();
    begin_cycle();
    /* P0: a rooted small node + 257 unrooted ones (records span 2 chunks) */
    Node *p = watch(new_node(sizeof(Node)));
    p->left = (Object *)o;
    rs->slot[0] = p;
    Node *dead = watch(new_node(sizeof(Node)));
    for (int i = 0; i < GC_NB_CAP; i++) (void)new_node(sizeof(Node));
    /* P1: a rooted VALUES + an unrooted large node */
    proc_id = 1;
    TValue *vv = watch(gc_alloc_values(2));
    vv[0] = obj_value((Object *)o2);
    rs->slot[1] = vv;
    Node *big = watch(new_node(LARGE));
    proc_id = 0;
    test_cond("nb fallback: records on both P, P0 over 2 chunks",
              nb_count(0) == GC_NB_CAP + 2 && nb_chunks(0) == 2 && nb_count(1) == 2);

    /* exhausted: later allocations stay black but are not registered */
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    Node *late = watch(new_node(sizeof(Node)));
    late->left = (Object *)o3;
    rs->slot[2] = late;
    Node *late_dead = watch(new_node(sizeof(Node)));
    test_cond("nb fallback: no registration after force_full",
              nb_count(0) == GC_NB_CAP + 2 && color_of(late) == GC_COLOR_BLACK);
    end_cycle();

    test_cond("nb fallback: reachable graph survives the full re-mark",
              was_freed(p) == 0 && was_freed(o) == 0 && was_freed(vv) == 0 &&
                  was_freed(o2) == 0 && was_freed(late) == 0 && was_freed(o3) == 0);
    test_cond("nb fallback: unreachable new-black collected at once",
              was_freed(dead) == 1 && was_freed(big) == 1 && was_freed(late_dead) == 1);
    /* only the full re-mark scanned: p, o, vv, o2, late, o3 -- none of the
     * discarded records (registered before force_full) was force-scanned */
    test_cond("nb fallback: records discarded unscanned", scanned() == 6);
    test_cond("nb fallback: state clean", cycle_clean());

    /* the next normal cycle registers and force-scans again; a fresh watch
     * set so a reused address never matches an earlier free */
    watch_reset();
    Node *o4 = old_node();
    begin_cycle();
    Node *q = watch(new_node(sizeof(Node)));
    q->left = (Object *)o4;
    rs->slot[3] = q;
    end_cycle();
    test_cond("nb fallback: next cycle force-scans again",
              was_freed(o4) == 0 && was_freed(q) == 0);
    /* rooted p, o, vv, o2, late, o3 + record q + its child o4 */
    test_cond("nb fallback: next cycle scans exactly 8", scanned() == 8);
    test_cond("nb fallback: next cycle state clean", cycle_clean());
    clear_roots();
}

/* ---- 9.5-9.6: the full CMS cycle (gc_cms_*) and its fallback ---- */

static int nr_collect_hook; /* on_collect invocations */

static void on_collect(const GCStats *st)
{
    (void)st;
    nr_collect_hook++;
}

/* every P returned its spans and settled its local counters */
static int mcaches_empty(void)
{
    for (int i = 0; i < MAX_PROCS; i++) {
        MCache *mc = &procs[i].mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
            if (mc->cur[sc]) return 0;
        }
        if (mc->local_bytes != 0 || mc->local_count != 0) return 0;
    }
    return 1;
}

/* the allocator tail ran once with this cycle's survivors */
static int finalize_ok(size_t collections, int hooks)
{
    size_t next = (gc.stats.last.alive_size + gc.stats.last.old_size) * 2;
    size_t min = gc_min_trigger();
    if (next < min) next = min;
    if (next > gc.max_size) next = gc.max_size;
    return gc.stats.collections == collections && nr_collect_hook == hooks && gc.count == 0 &&
           gc.trigger == next;
}

static void test_cycle_normal(void)
{
    watch_reset();
    clear_roots();
    Node *a = old_node();
    Node *b = old_node();
    rs->slot[0] = a;
    size_t coll = gc.stats.collections;
    int hooks = nr_collect_hook;

    begin_cycle();
    test_cond("cycle: STW-1 publishes GC_CO_MARK", gc_phase() == GC_CO_MARK);
    test_cond("cycle: initial mark grayed the rooted node", color_of(a) == GC_COLOR_GRAY);
    /* Overwrite the edge before Remark: only the P-local WB retains b. */
    gc_wb_store_ptr((void **)&a->left, b);
    gc_wb_store_ptr((void **)&a->left, NULL);
    test_cond("cycle: only P0's barrier record holds b",
              !a->left && color_of(b) == GC_COLOR_WHITE && procs[0].wb->count == 1 &&
                  procs[0].wb->entries[0] == b);
    /* both P take fresh spans during GC_CO_MARK */
    Node *n0 = watch(new_node(sizeof(Node)));
    proc_id = 1;
    Node *n1 = watch(new_node(sizeof(Node)));
    proc_id = 0;
    rs->slot[1] = n0;
    rs->slot[2] = n1;
    gc_co_mark();
    end_cycle();
    test_cond("cycle: normal path, no fallback", last_fallback == 0 && mark_phase == GC_SWEEP);
    test_cond("cycle: barrier-only target survives as floating garbage",
              was_freed(b) == 0 && vst.floating == 1);
    test_cond("cycle: new-black on both P survive", was_freed(n0) == 0 && was_freed(n1) == 0);
    test_cond("cycle: STW-2 returned every P's spans", mcaches_empty());
    test_cond("cycle: finalize ran exactly once", finalize_ok(coll + 1, hooks + 1));
    test_cond("cycle: state clean", cycle_clean());

    /* drop every root: one cycle frees all, the next has nothing to free */
    clear_roots();
    begin_cycle();
    end_cycle();
    test_cond("next cycle: barrier-only target reclaimed", was_freed(b) == 1);
    test_cond("empty cycle: unrooted graph freed", nr_watched_freed() == 4);
    test_cond("empty cycle: finalize once more", finalize_ok(coll + 2, hooks + 2));
    begin_cycle();
    end_cycle();
    test_cond("empty cycle: nothing left to free", gc.stats.last.freed == 0);
    test_cond("empty cycle: no double count", finalize_ok(coll + 3, hooks + 3));
    test_cond("empty cycle: state clean", cycle_clean());
}
/* one filled WBBuffer + a partial one on P0: filled + local records */
#define NR_WB (GC_WB_CAP + 8)
static Node *wbn[NR_WB];

static Node *wb_graph(void)
{
    Node *holder = old_node();
    for (int i = 0; i < NR_WB; i++) wbn[i] = old_node();
    rs->slot[0] = holder;
    return holder;
}

static void wb_store_all(Node *holder)
{
    for (int i = 0; i < NR_WB; i++) gc_wb_store_ptr((void **)&holder->left, wbn[i]);
}

static void test_cycle_force_full_early(void)
{
    watch_reset();
    clear_roots();
    Node *h = wb_graph();
    size_t coll = gc.stats.collections;
    int hooks = nr_collect_hook;

    begin_cycle();
    wb_store_all(h); /* one filled buffer + 8 partial records */
    Node *nb = watch(new_node(LARGE)); /* registered new-black */
    rs->slot[1] = nb;
    test_cond("early: filled + partial + new-black pending",
              gc.wbq.filled_head != NULL && procs[0].wb->count == 8 && nb_count(0) == 1);
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    size_t before = scanned();
    gc_co_mark(); /* observes force_full: early exit, nothing consumed */
    test_cond("early: concurrent loop exits without consuming",
              gc.wbq.filled_head != NULL && scanned() == before);
    end_cycle();
    test_cond("early: fallback taken", last_fallback == 1 && mark_phase == GC_FULL);
    test_cond("early: buffer exhaustion is not heap pressure",
              gc.stats.buffer_fallbacks == before_cycle.buffer_fallbacks + 1 &&
              gc.stats.pressure_fallbacks == before_cycle.pressure_fallbacks);
    /* the full re-mark keeps h, its last stored child and nb; the others
     * were only reachable through the overwritten slot */
    test_cond("early: live graph survives",
              was_freed(h) == 0 && was_freed(wbn[NR_WB - 1]) == 0 && was_freed(nb) == 0);
    test_cond("early: overwritten targets collected at once",
              was_freed(wbn[0]) == 1 && was_freed(wbn[NR_WB - 2]) == 1);
    test_cond("early: queues and buffers dropped",
              gc.wbq.filled_head == NULL && procs[0].wb->count == 0 && cycle_clean());
    test_cond("early: one finalize", finalize_ok(coll + 1, hooks + 1));
    clear_roots();
}

static void test_cycle_force_full_late(void)
{
    watch_reset();
    clear_roots();
    Node *h = wb_graph();
    Node *o = old_node();

    begin_cycle();
    wb_store_all(h);
    gc_co_mark(); /* normal exit: the filled buffer is consumed */
    test_cond("late: concurrent loop consumed the filled queue",
              gc.wbq.filled_head == NULL && color_of(wbn[0]) != GC_COLOR_WHITE);
    /* a last write sets force_full after the concurrent loop ended */
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    Node *late = watch(new_node(sizeof(Node)));
    late->left = (Object *)o;
    rs->slot[1] = late;
    end_cycle();
    test_cond("late: STW-2 final check takes the fallback",
              last_fallback == 1 && mark_phase == GC_FULL);
    test_cond("late: consumed-but-dead targets collected",
              was_freed(wbn[0]) == 1 && was_freed(wbn[NR_WB - 1]) == 0);
    test_cond("late: unregistered late object + child survive",
              was_freed(late) == 0 && was_freed(o) == 0);
    test_cond("late: state clean", cycle_clean() && procs[0].wb->count == 0);
    clear_roots();
}

/* normal -> fallback -> normal: no state or stats drift between cycles */
static void test_cycle_sequence(void)
{
    watch_reset();
    clear_roots();
    size_t coll = gc.stats.collections;
    int hooks = nr_collect_hook;
    Node *keep = old_node();
    rs->slot[0] = keep;

    begin_cycle();
    end_cycle();
    int ok1 = last_fallback == 0 && cycle_clean();

    begin_cycle();
    Node *dead = watch(new_node(sizeof(Node)));
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    end_cycle();
    int ok2 = last_fallback == 1 && cycle_clean() && was_freed(dead) == 1;

    begin_cycle();
    Node *n = watch(new_node(sizeof(Node)));
    gc_wb_store_ptr((void **)&keep->left, n);
    end_cycle();
    int ok3 = last_fallback == 0 && cycle_clean();
    test_cond("sequence: normal / fallback / normal each clean", ok1 && ok2 && ok3);
    test_cond("sequence: live objects kept", was_freed(keep) == 0 && was_freed(n) == 0);
    test_cond("sequence: three finalizes, no drift", finalize_ok(coll + 3, hooks + 3));
    clear_roots();
}

/* ---- 9.9: multi-cycle stability (span conservation, no count drift) ---- */

/* list kinds a span was found in by heap_audit */
enum { HA_PARTIAL = 1, HA_FULL, HA_READY, HA_RELEASED };

typedef struct _HeapAudit {
    size_t partial;
    size_t full;
    size_t ready;
    size_t released;
} HeapAudit;

/* Record one list visit: the span must be a real meta of a known arena
 * (never metas[0]) and must not have been seen in any list before. */
static int ha_visit(GCArena **arenas, size_t na, uint8_t *seen, GCSpan *s, uint8_t kind)
{
    uintptr_t sp = (uintptr_t)s;
    for (size_t a = 0; a < na; a++) {
        /* integer addresses: arenas are distinct objects, no pointer order */
        uintptr_t first = (uintptr_t)&arenas[a]->metas[1];
        uintptr_t end = (uintptr_t)&arenas[a]->metas[GC_SPANS_PER_ARENA];
        if (sp < first || sp >= end) continue;
        if ((sp - first) % sizeof(GCSpan) != 0) return 0;
        size_t idx = a * (size_t)GC_SPANS_PER_ARENA + 1 + (sp - first) / sizeof(GCSpan);
        if (seen[idx]) return 0;
        seen[idx] = kind;
        return gc_span_of(s->base) == s && s->owner == -1;
    }
    return 0;
}

/* Recount a central span from its headers, never from nfree: every used
 * slot below bump is white after a sweep, the freelist holds exactly the
 * FREE slots below bump, and nfree must equal FREE + never-used. */
static int ha_span(GCSpan *s, int sc, size_t *live, size_t *bytes)
{
    if (s->sizeclass != sc || s->bump > s->nslots) return 0;
    if (s->slot_size != gc_class_slot(sc)) return 0;
    if (s->nslots != GC_SPAN_SIZE / s->slot_size) return 0;
    size_t used = 0;
    size_t free_slots = 0;
    for (uint16_t i = 0; i < s->bump; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (hdr->color == 0) {
            free_slots++;
        } else {
            if (hdr->color != GC_COLOR_WHITE || hdr->age == 255) return 0;
            if (!(hdr->flags & GC_F_SMALL)) return 0;
            used++;
        }
    }
    uintptr_t lo = (uintptr_t)s->base;
    uintptr_t hi = lo + (uintptr_t)s->bump * s->slot_size;
    size_t nlist = 0;
    for (char *p = s->freelist; p; p = *(void **)(p + GC_SLOT_HDR)) {
        /* integer addresses: a corrupt link may point anywhere */
        uintptr_t pa = (uintptr_t)p;
        if (pa < lo || pa >= hi) return 0;
        if ((pa - lo) % s->slot_size != 0) return 0;
        if (((GCHeader *)p)->color != 0) return 0;
        if (++nlist > free_slots) return 0;
    }
    if (nlist != free_slots) return 0;
    if (used + (size_t)s->nfree != s->nslots) return 0;
    if (s->nfree != free_slots + (size_t)(s->nslots - s->bump)) return 0;
    *live += used;
    *bytes += used * s->slot_size;
    return 1;
}

/* Independent heap audit after a cycle (world stopped, nothing allocated
 * since). Every span of every arena must be visited exactly once across the
 * central partial/full and empty ready/released lists; list lengths match
 * their counters; live slots and large blocks are recounted from their
 * headers and must reproduce the collector's totals. `out` gets the counts. */
static int heap_audit(HeapAudit *out)
{
    size_t na = gc.spans.narenas;
    size_t total = na * (size_t)GC_SPANS_PER_ARENA;
    GCArena **arenas = calloc(na + 1, sizeof(*arenas));
    uint8_t *seen = calloc(total + 1, 1);
    int ok = arenas && seen;
    size_t k = 0;
    GCArena *ar;
    if (ok) {
        list_foreach(ar, link, &gc.spans.arenas) {
            if (k == na) {
                ok = 0;
                break;
            }
            arenas[k++] = ar;
        }
        if (k != na) ok = 0;
    }

    HeapAudit h = { 0 };
    size_t live = 0;
    size_t bytes = 0;
    GCSpan *s;
    for (int sc = 0; ok && sc < GC_NUM_CLASSES; sc++) {
        GCCentral *c = &gc.spans.central[sc];
        list_foreach(s, link, &c->partial) {
            if (!ha_visit(arenas, na, seen, s, HA_PARTIAL) || !ha_span(s, sc, &live, &bytes) ||
                s->nfree == 0 || s->nfree == s->nslots) {
                ok = 0;
                break;
            }
            h.partial++;
        }
        list_foreach(s, link, &c->full) {
            if (!ok) break;
            if (!ha_visit(arenas, na, seen, s, HA_FULL) || !ha_span(s, sc, &live, &bytes) ||
                s->nfree != 0) {
                ok = 0;
                break;
            }
            h.full++;
        }
    }
    if (ok) {
        list_foreach(s, link, &gc.spans.empty_ready) {
            if (!ha_visit(arenas, na, seen, s, HA_READY) || s->bump != 0 || s->freelist) {
                ok = 0;
                break;
            }
            h.ready++;
        }
    }
    if (ok) {
        list_foreach(s, link, &gc.spans.empty_released) {
            if (!ha_visit(arenas, na, seen, s, HA_RELEASED) || s->bump != 0 || s->freelist) {
                ok = 0;
                break;
            }
            h.released++;
        }
    }
    if (ok && (h.ready != gc.spans.nempty_ready || h.released != gc.spans.nempty_released))
        ok = 0;
    /* every usable span seen exactly once (metas[0] never) */
    for (size_t i = 0; ok && i < total; i++) {
        int meta0 = i % (size_t)GC_SPANS_PER_ARENA == 0;
        if (meta0 != (seen[i] == 0)) ok = 0;
    }

    size_t nlarge = 0;
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) {
        if (lg->hdr.color != GC_COLOR_WHITE || lg->hdr.age == 255) ok = 0;
        nlarge++;
        bytes += sizeof(GCLarge) + lg->hdr.size;
    }
    free(arenas);
    free(seen);
    if (out) *out = h;
    return ok && live + nlarge == (size_t)CNT_GET(gc.nr_normal) &&
           bytes + gc.perm_size == (size_t)CNT_GET(gc.used_size);
}

static int span_in(List *list, GCSpan *s)
{
    GCSpan *x;
    list_foreach(x, link, list) {
        if (x == s) return 1;
    }
    return 0;
}

#define ST_SIZE 1100 /* class 1152: used by no other test here */

/* Deterministic span state machine across real cycles, independent of the
 * allocation history: empty -> full -> partial -> full (black freelist
 * reuse) -> empty, audited after every cycle. */
static void test_span_transitions(void)
{
    int sc = gc_size_class(ST_SIZE);
    GCCentral *c = &gc.spans.central[sc];
    watch_reset();
    clear_roots();
    proc_id = 0;
    begin_cycle();
    end_cycle();
    test_cond("span: class starts with no central span",
              list_empty(&c->partial) && list_empty(&c->full));

    int n = (int)(GC_SPAN_SIZE / gc_class_slot(sc));
    TValue *held = gc_alloc_values(n);
    for (int i = 0; i < n; i++) held[i] = obj_value((Object *)new_node(ST_SIZE));
    rs->slot[0] = held;
    GCSpan *s = gc_span_of(held[0].obj);
    int same = 1;
    for (int i = 1; i < n; i++) same = same && gc_span_of(held[i].obj) == s;
    test_cond("span: one fresh span holds the whole batch", same && s->nslots == n);

    begin_cycle();
    end_cycle();
    test_cond("span: all live after sweep -> full",
              span_in(&c->full, s) && s->nfree == 0 && heap_audit(NULL));

    void *slot = hdr_of(held[0].obj);
    held[0] = nil_value;
    begin_cycle();
    end_cycle();
    test_cond("span: one freed -> partial with that slot on the freelist",
              span_in(&c->partial, s) && s->nfree == 1 && s->freelist == slot &&
                  heap_audit(NULL));

    begin_cycle();
    Node *x = new_node(ST_SIZE); /* refill takes the partial span */
    gc_wb_store(&held[0], obj_value((Object *)x));
    test_cond("span: black allocation reuses the freed slot",
              hdr_of(x) == slot && color_of(x) == GC_COLOR_BLACK && nb_at(0, 0) == x);
    end_cycle();
    test_cond("span: refilled slot live after sweep -> full again",
              span_in(&c->full, s) && s->nfree == 0 && heap_audit(NULL));

    clear_roots();
    begin_cycle();
    end_cycle();
    test_cond("span: everything freed -> empty (ready or released)",
              (span_in(&gc.spans.empty_ready, s) || span_in(&gc.spans.empty_released, s)) &&
                  !span_in(&c->partial, s) && !span_in(&c->full, s) && heap_audit(NULL));
}

#define MC_ROUNDS 300 /* > 254: the long-lived node reaches the age cap */
#define MC_SHORT  64  /* short-lived new-black objects per cycle */
#define MC_FULLN  40  /* > slots per 2000-byte span: fills a span */

/* normal / buffer-exhaustion fallback / pressure fallback in turn, both P,
 * every small size range plus large, VALUES-held full spans, freelist reuse,
 * a new-black holder that is the only path to an old white node (the newly
 * created G pattern: registered, then force-scanned by Remark) */
static void test_multi_cycle(void)
{
    static const int sizes[] = { 16, 64, 200, 700, 1500, GC_SMALL_MAX, LARGE };
    const int nsizes = (int)(sizeof(sizes) / sizeof(sizes[0]));
    watch_reset();
    clear_roots();
    begin_cycle();
    end_cycle();
    begin_cycle();
    end_cycle();
    size_t base_used = CNT_GET(gc.used_size);
    size_t base_normal = CNT_GET(gc.nr_normal);
    size_t pf0 = gc.stats.pressure_fallbacks;
    size_t bf0 = gc.stats.buffer_fallbacks;
    test_cond("multi: baseline heap audit", heap_audit(NULL));

    Node *keep = new_node(sizeof(Node));
    rs->slot[0] = keep;
    int audit_ok = 1;
    int survive_ok = 1;
    int nb_ok = 1;
    int fallback_ok = 1;
    int reuse_hits = 0;
    int finalize_all = 1;
    int short_ok = 1;
    int seen_partial = 0;
    int seen_ready = 0;
    for (int i = 0; i < MC_ROUNDS; i++) {
        int mode = i % 3;
        int pid = i & 1;
        int q = 1 - pid;
        watch_reset();
        watch(keep);

        /* GC_DONE on P pid: garbage of every size, a rooted object replacing
         * last round's, and a VALUES array holding a full span's worth */
        proc_id = pid;
        for (int j = 0; j < nsizes; j++) {
            if ((size_t)sizes[j] >= sizeof(Node)) new_node(sizes[j]);
            gc_alloc_bytes(sizes[j]);
        }
        gc_alloc_values(3);
        rs->slot[1] = new_node(sizes[1 + i % (nsizes - 1)]);
        TValue *held = gc_alloc_values(MC_FULLN);
        for (int j = 0; j < MC_FULLN; j++) held[j] = obj_value((Object *)new_node(2000));
        rs->slot[2] = held;
        Node *w = watch(new_node(sizeof(Node)));

        /* GC_CO_MARK on the other P */
        begin_cycle();
        proc_id = q;
        GCSpan *ps = list_first(&gc.spans.central[gc_size_class(sizeof(Node))].partial, GCSpan,
                                link);
        void *expect = NULL;
        if (ps) expect = ps->freelist;
        Node *c = watch(new_node(sizeof(Node)));
        if (expect && (void *)hdr_of(c) == expect) reuse_hits++;
        if (color_of(c) != GC_COLOR_BLACK || nb_count(q) == 0 ||
            nb_at(q, nb_count(q) - 1) != c) {
            nb_ok = 0;
        }
        c->left = (Object *)w; /* initializing store: no barrier */
        gc_wb_store_ptr((void **)&keep->left, c);
        int short_ids[MC_SHORT + 1];
        for (int k = 0; k < MC_SHORT; k++) {
            if (k & 1) {
                short_ids[k] = watch_id(new_node(sizeof(Node)));
            } else {
                short_ids[k] = watch_id(new_node(700));
            }
        }
        short_ids[MC_SHORT] = watch_id(new_node(LARGE));
        proc_id = 0;

        size_t saved_max = gc.max_size;
        size_t saved_trigger = gc.trigger;
        size_t coll = gc.stats.collections + 1;
        int hooks = nr_collect_hook + 1;
        if (mode == 1) atomic_store_explicit(&gc.force_full, 1, memory_order_release);
        if (mode == 2) gc.max_size = 1; /* STW-2 sees settled usage over the cap */
        end_cycle();
        /* the unified tail ran once, with this cycle's survivors and cap */
        if (!finalize_ok(coll, hooks)) finalize_all = 0;
        if (mode == 2) {
            gc.max_size = saved_max;
            gc.trigger = saved_trigger;
        }

        if (last_fallback != (mode != 0)) fallback_ok = 0;
        /* each short-lived new-black object individually: floating (kept)
         * on the normal path, reclaimed by the full re-mark on fallback */
        for (int k = 0; k <= MC_SHORT; k++) {
            if (watched_freed[short_ids[k]] != (mode != 0)) short_ok = 0;
        }
        if (was_freed(keep) != 0 || was_freed(c) != 0 || was_freed(w) != 0) survive_ok = 0;
        if (color_of(c) != GC_COLOR_WHITE || color_of(w) != GC_COLOR_WHITE) survive_ok = 0;
        HeapAudit ha;
        if (!heap_audit(&ha) || !mcaches_empty() || !cycle_clean() || gc.count != 0) audit_ok = 0;
        if (ha.partial) seen_partial = 1;
        if (ha.ready) seen_ready = 1;
    }
    test_cond("multi: every cycle conserves spans and recounts totals", audit_ok);
    /* full after sweep is not guaranteed here (garbage of the same class
     * shares the spans); test_span_transitions covers it deterministically */
    test_cond("multi: partial spans exercised", seen_partial);
    test_cond("multi: empty ready spans exercised", seen_ready);
    test_cond("multi: one finalize and on_collect per cycle, trigger exact", finalize_all);
    test_cond("multi: short-lived new-black floating on normal, freed on fallback", short_ok);
    test_cond("multi: new-black holder keeps its old white child alive", survive_ok);
    test_cond("multi: black allocation registered on its P every cycle", nb_ok);
    test_cond("multi: freelist slot reused by black allocation", reuse_hits > 0);
    test_cond("multi: normal and fallback paths taken per mode", fallback_ok);
    test_cond("multi: fallback reasons counted exactly",
              gc.stats.pressure_fallbacks == pf0 + MC_ROUNDS / 3 &&
                  gc.stats.buffer_fallbacks == bf0 + MC_ROUNDS / 3);
    test_cond("multi: long-lived age saturates at 254", hdr_of(keep)->age == 254);

    clear_roots();
    begin_cycle();
    end_cycle();
    begin_cycle();
    end_cycle();
    test_cond("multi: heap returns to baseline, no drift",
              CNT_GET(gc.used_size) == base_used && CNT_GET(gc.nr_normal) == base_normal &&
                  heap_audit(NULL));
}

/* a freed slot is reused by the next same-size allocation: the tracker must
 * keep the two lifetimes apart (the newest record wins) */
static void test_watch_address_reuse(void)
{
    watch_reset();
    clear_roots();
    begin_cycle();
    end_cycle(); /* collect ordinary nodes from the preceding test */
    Node *anchor = watch(new_node(sizeof(Node)));
    rs->slot[0] = anchor;
    Node *x = new_node(sizeof(Node));
    int first = watch_id(x);
    GCSpan *span = gc_span_of(anchor);
    void *slot = hdr_of(x);
    test_cond("reuse: anchor shares the first allocation's span", gc_span_of(x) == span);
    begin_cycle();
    end_cycle();
    List *partial = &gc.spans.central[gc_size_class(sizeof(Node))].partial;
    test_cond("reuse: anchor kept the only partial span",
              partial->next == &span->link && partial->prev == &span->link);
    test_cond("reuse: first lifetime freed to freelist head",
              watched_freed[first] == 1 && span->freelist == slot);

    Node *y = new_node(sizeof(Node));
    int second = watch_id(y);
    rs->slot[1] = y;
    test_cond("reuse: same slot, distinct lifetimes", hdr_of(y) == slot && first != second);
    begin_cycle();
    end_cycle();
    test_cond("reuse: only first lifetime freed",
              watched_freed[first] == 1 && watched_freed[second] == 0 && was_freed(y) == 0);
    rs->slot[1] = NULL;
    begin_cycle();
    end_cycle();
    test_cond("reuse: both lifetimes freed, anchor still live",
              watched_freed[first] == 1 && watched_freed[second] == 1 && was_freed(anchor) == 0);
    clear_roots();
}

static void test_slow_path_collect(void)
{
    /* return every P's spans while both P are visible (P1 allocated in
     * test_multi_p), so the sweep sees all slots; the next small alloc on P0
     * enters gc_refill */
    gc_flush_mcaches();
    int empty = 1;
    for (int i = 0; i < MAX_PROCS; i++) {
        MCache *mc = &procs[i].mc;
        for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
            if (mc->cur[sc]) empty = 0;
        }
        if (mc->local_bytes != 0 || mc->local_count != 0) empty = 0;
    }
    test_cond("slow: every P's mcache returned before shrinking", empty);
    /* only the test thread runs: a real STW waits for one mutator; P1 stays
     * empty and allocates nothing below */
    nmutators = 1;

    gc.trigger = 0;
    uint64_t done = gc.done;
    Node *s = new_node(sizeof(Node));
    test_cond("slow small: refill collected", gc.done == done + 1);
    test_cond("slow small: white after collect", color_of(s) == GC_COLOR_WHITE);

    gc.trigger = 0;
    done = gc.done;
    Node *l = new_node(LARGE);
    test_cond("slow large: collected", gc.done == done + 1);
    test_cond("slow large: white after collect", color_of(l) == GC_COLOR_WHITE);
    test_cond("slow: nothing registered", nb_count(0) == 0);

    nmutators = DEFAULT_PROCS;
}


/* ---- real startup window: after gc_init, before gc_ready ---- */

/* collection not enabled yet (the GC thread exists but cannot collect): a
 * thread without a P may allocate, perm included, and never collects */
static void test_startup_window(void)
{
    test_cond("startup: not ready after gc_init",
              atomic_load_explicit(&gc.ready, memory_order_acquire) == 0);
    size_t saved = gc.trigger;
    gc.trigger = 0;
    uint64_t done = gc.done;
    no_p = 1;
    Node *perm = new_perm_node(0);
    Node *l = new_node(LARGE);
    no_p = 0;
    gc.trigger = saved;
    test_cond("startup: no-P allocations allowed",
              color_of(perm) == GC_COLOR_WHITE && color_of(l) == GC_COLOR_WHITE);
    test_cond("startup: never collects", gc.done == done);
}

/* ---- illegal calls: forked children ---- */

/* exit code of a child whose SIGABRT was caught: abort() never reaches the
 * kernel's core handling (a piped core_pattern such as apport costs ~1 s per
 * death even with RLIMIT_CORE 0) */
#define CHILD_ABORTED 86

static void on_child_abort(int sig)
{
    (void)sig;
    _exit(CHILD_ABORTED);
}

/* Called by a child right before its illegal operation, after its collector
 * is set up: only an abort from the checked call reports CHILD_ABORTED; an
 * abort during setup stays a plain SIGABRT and fails the death test. */
static void expect_abort(void)
{
    if (signal(SIGABRT, on_child_abort) == SIG_ERR) _exit(3);
}

/* R3: an abort counts only after hk_reject checked the state at the refusal;
 * an abort that skipped the observation point exits 99 and fails the test */
static void on_reject_abort(int sig)
{
    (void)sig;
    if (!hk_rej_hit) _exit(99);
    _exit(CHILD_ABORTED);
}

static void expect_reject_abort(void)
{
    hk_rej_hit = 0;
    if (signal(SIGABRT, on_reject_abort) == SIG_ERR) _exit(3);
}

/* Children are forked BEFORE the parent's gc_init, so the parent is still
 * single-threaded at every fork. Each child builds its own collector through
 * the real lifecycle. alarm() bounds a child whose check regressed into a
 * blocking gc_collect. Returns the raw wait status, -1 when fork / waitpid
 * fails. */
static int run_child(void (*fn)(void))
{
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        alarm(10);
        /* keep the expected panic message out of the test log */
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            if (fd != STDERR_FILENO) close(fd);
        }
        __failed_tests = 0; /* only this child's checks determine its status */
        fn();
        if (__failed_tests) {
            fflush(stdout);
            _exit(EXIT_FAILURE);
        }
        _exit(0);
    }
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) return -1;
    return st;
}

static int dies(void (*fn)(void))
{
    int st = run_child(fn);
    if (st == -1) return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == CHILD_ABORTED;
}

static int lives(void (*fn)(void))
{
    int st = run_child(fn);
    if (st == -1) return 0;
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 1;
    if (WIFEXITED(st)) {
        printf("    child exited with %d\n", WEXITSTATUS(st));
    } else if (WIFSIGNALED(st)) {
        printf("    child killed by signal %d\n", WTERMSIG(st));
    }
    return 0;
}

/* a child's collector, through the real lifecycle */
static void child_init(void)
{
    gc_init();
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
}

static void child_ready(void)
{
    child_init();
    gc_ready();
}

/* In a child with the real worker joined, drive stopped-world cycles and
 * delay consumption deterministically. No synthetic ticket can wake FULL. */
static void ticket_sequence(void)
{
    child_ready();
    gc_stop();
    gc_alloc_bytes(LARGE);
    pthread_mutex_lock(&gc.lock);
    gc_register_request(&procs[0], 0);
    pthread_mutex_unlock(&gc.lock);
    no_p = 1; /* GC driver; P0 stays parked until it consumes ticket 1 */
    begin_cycle();
    proc_id = 1;
    no_p = 0;
    pthread_mutex_lock(&gc.lock);
    gc_register_request(kl_p_current(), 0);
    pthread_mutex_unlock(&gc.lock);
    no_p = 1; /* both requesters are parked */
    end_cycle();
    pthread_mutex_lock(&gc.lock);
    gc_publish_batch();
    no_p = 0; /* P1 consumes and can run; P0 has not consumed */
    if (last_fallback || gc.done != 2 || gc_consume_result(kl_p_current()) != 1) _exit(4);
    pthread_mutex_unlock(&gc.lock);

    /* Two pieces of garbage, including one black allocation that only a
     * full re-mark can reclaim. Leave real work in the filled WB queue. */
    void *target = gc_alloc_bytes(LARGE);
    void *slot = NULL;
    no_p = 1;
    begin_cycle();
    no_p = 0;
    gc_alloc_bytes(LARGE);
    for (int i = 0; i <= GC_WB_CAP; i++) gc_wb_store_ptr(&slot, target);
    WBBuffer *filled = gc.wbq.filled_head;
    test_cond("tickets: work pending before pressure", filled && !atomic_load(&gc.force_full));
    pthread_mutex_lock(&gc.lock);
    gc_register_request(kl_p_current(), 1);
    pthread_mutex_unlock(&gc.lock);
    no_p = 1;
    test_cond("tickets: CO_MARK request immediately forces full", atomic_load(&gc.force_full));
    gc_co_mark();
    test_cond("tickets: pressure leaves queued work for fallback", gc.wbq.filled_head == filled);
    end_cycle();
    pthread_mutex_lock(&gc.lock);
    gc_publish_batch();
    no_p = 0;
    test_cond("tickets: pressure fallback publishes two freed blocks",
              last_fallback && mark_phase == GC_FULL && gc.stats.pressure_fallbacks == 1 &&
              !gc.stats.buffer_fallbacks && gc.done == 3 && gc_consume_result(kl_p_current()) == 2);
    pthread_mutex_unlock(&gc.lock);

    for (int i = 0; i < 3; i++) gc_alloc_bytes(LARGE);
    no_p = 1;
    begin_cycle();
    end_cycle(); /* cutoff is still 3, P0 has not consumed ticket 1 */
    test_cond("tickets: next cycle is normal", !last_fallback && gc.stats.last.freed == 3 &&
              gc.stats.pressure_fallbacks == 1 && !gc.stats.buffer_fallbacks);
    /* World resumed, completion not yet published: only P1 is free to
     * allocate. Prepare the next batch before it too becomes a waiter. */
    no_p = 0;
    for (int i = 0; i < 4; i++) gc_alloc_bytes(LARGE);
    pthread_mutex_lock(&gc.lock);
    gc_register_request(kl_p_current(), 1); /* before publish, after cutoff */
    no_p = 1;
    gc_publish_batch();
    if (gc.done != 3 || gc.requests != 4 || !gc.pressure_pending) _exit(5);
    pthread_mutex_unlock(&gc.lock);
    begin_cycle();
    if (!atomic_load(&gc.force_full)) _exit(6);
    end_cycle();
    pthread_mutex_lock(&gc.lock);
    gc_publish_batch();
    no_p = 0;
    if (!last_fallback || gc.stats.pressure_fallbacks != 2 || gc.stats.buffer_fallbacks ||
        gc.done != 4 || gc_consume_result(kl_p_current()) != 4)
        _exit(7);
    proc_id = 0;
    if (gc_consume_result(kl_p_current()) != 1) _exit(7);
    pthread_mutex_unlock(&gc.lock);

    begin_cycle();
    gc.max_size = gc_used_total();
    gc_alloc_bytes(32); /* charge stays local until STW-2 */
    if (gc_used_total() > gc.max_size || atomic_load(&gc.force_full)) _exit(8);
    end_cycle();
    if (!last_fallback || gc.stats.pressure_fallbacks != 3) _exit(9);
}

static void die_pressure(void)
{
    nmutators = 1;
    child_ready();
    gc.trigger = gc.max_size = 1;
    expect_abort();
    gc_alloc_bytes(LARGE);
}

static void *requesting_allocator(void *arg)
{
    gc_alloc_bytes((int)(intptr_t)arg);
    return NULL;
}

/* P1 withholds its safepoint until the request is visible: inspect the
 * actual classification made by the allocation path, not a mock request. */
static void allocation_requests(void)
{
    child_ready();
    proc_id = 1;
    for (int i = 0; i < 3; i++) {
        gc.trigger = gc.max_size = GC_DEFAULT_MAX_SIZE;
        gc_alloc_bytes(LARGE);
        gc_flush_mcaches();
        int size = 32;
        size_t used = gc_used_total();
        if (i == 1) {
            /* The requesting P settles these local bytes on a refill in
             * a different size class, crossing the limit before register. */
            proc_id = 0;
            gc_alloc_bytes(16);
            proc_id = 1;
            gc.max_size = used;
            size = 512;
        } else if (i == 2) {
            size = LARGE;
            gc.max_size = gc_used_total() + sizeof(GCLarge) + LARGE - 1;
        }
        gc.trigger = used;
        pthread_t th;
        if (pthread_create(&th, NULL, requesting_allocator, (void *)(intptr_t)size)) _exit(10);
        for (;;) {
            pthread_mutex_lock(&gc.lock);
            int registered = procs[0].gc_request.ticket != 0;
            int pressure = gc.pressure_pending;
            pthread_mutex_unlock(&gc.lock);
            if (registered) {
                if (pressure != (i != 0)) _exit(11);
                break;
            }
            sched_yield();
        }
        kl_enter_safepoint();
        pthread_join(th, NULL);
        kl_leave_safepoint();
    }
}

/* 10A.1 exit quiescence: the door closes, nothing collects again, and the
 * call is idempotent; gc_stop/gc_fini still work afterwards */
static void quiesce_closes_requests(void)
{
    child_ready();
    nmutators = 1; /* only this thread is a mutator: a real STW completes */
    gc_collect();
    gc_quiesce();
    if (!gc_quiesced() || atomic_load(&gc.ready)) _exit(20);
    gc_quiesce(); /* idempotent */
    uint64_t done = gc.done;
    gc.trigger = 0; /* over the trigger: must not request a collection */
    gc_alloc_bytes(LARGE);
    (void)new_node(sizeof(Node));
    if (gc.done != done || gc.requests != done) _exit(21);
    gc_fini();
}

static void die_collect_after_quiesce(void)
{
    child_ready();
    gc_quiesce();
    expect_abort();
    gc_collect();
}

/* tearing down under a live cycle must be refused, never silently passed */
static void die_quiesce_in_cycle(void)
{
    child_ready();
    gc_cms_begin(); /* simulated: GC_CO_MARK, barrier on */
    expect_abort();
    gc_quiesce();
}

static void die_quiesce_unconsumed(void)
{
    child_ready();
    pthread_mutex_lock(&gc.lock);
    /* ticket 1 completed (done == requests) but never consumed: non-zero */
    gc.requests = gc.done = gc.cutoff = 1;
    procs[1].gc_request.ticket = 1;
    pthread_mutex_unlock(&gc.lock);
    expect_abort();
    gc_quiesce();
}

/* strict precondition: a registered but unserved request is refused, not drained */
static void die_quiesce_pending(void)
{
    child_ready();
    pthread_mutex_lock(&gc.lock);
    gc.requests = 1; /* done stays 0: a cycle is owed */
    pthread_mutex_unlock(&gc.lock);
    expect_abort();
    gc_quiesce();
}

/* a requester that passed the lock-free ready check before the door closed:
 * modeled by quiesced=1 with ready still 1; the under-lock re-check refuses */
static void die_request_after_close(void)
{
    child_ready();
    pthread_mutex_lock(&gc.lock);
    gc.quiesced = 1;
    pthread_mutex_unlock(&gc.lock);
    expect_abort();
    gc_collect();
}

static void die_ready_after_quiesce(void)
{
    child_ready();
    gc_quiesce();
    expect_abort();
    gc_ready();
}

/* 10A.5 real race: a requester passed the lock-free ready check, THEN the
 * exit door closes on another thread. The under-lock re-check must refuse
 * it: no ticket registered, no cycle run, then the abort. */
static size_t rq_cycles;

static void *rq_requester(void *arg)
{
    (void)arg;
    proc_id = 0;
    gc_collect(); /* pauses in the hook, then must abort */
    return NULL;
}

static void die_request_races_quiesce(void)
{
    nmutators = 1;
    child_ready();
    rq_cycles = gc.stats.collections;
    atomic_store_explicit(&hk_req_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, rq_requester, NULL)) _exit(95);
    hk_wait_ge(&hk_req_reached, 1); /* past the ready check, no lock yet */
    no_p = 1;
    gc_quiesce(); /* the door closes on this thread */
    pthread_mutex_lock(&gc.lock);
    int clean = gc.requests == gc.done && !procs[0].gc_request.ticket;
    pthread_mutex_unlock(&gc.lock);
    if (!clean || gc.stats.collections != rq_cycles) _exit(96);
    hk_rej_reqs = gc.requests;
    hk_rej_done = gc.done;
    hk_rej_cycles = rq_cycles;
    hk_rej_cms = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_rej_on, 1, memory_order_relaxed);
    expect_reject_abort();
    /* release: publishes hk_rej_* to the requester's acquire */
    atomic_store_explicit(&hk_req_go, 1, memory_order_release);
    pthread_join(t, NULL);
    _exit(97); /* the requester returned instead of aborting */
}

/* repeated gc_ready before quiescence stays compatible */
static void live_ready_twice(void)
{
    child_ready();
    gc_ready();
    gc_quiesce();
    gc_stop();
}

/* ---- 10A.2: the stop gate, deterministic interleavings ---- */

static _Atomic int gt_step;  /* driver -> mutator */
static _Atomic int gt_left;  /* mutator left the stop set */
static _Atomic int gt_closed; /* GC-side helper closed the gate */
static int gt_payload;       /* plain, non-atomic: HB must carry it */
static int gt_seen;
/* phase each resumed mutator observed first (relaxed: the gate gives HB) */
static int gt_phase_seen;

/* STW-1 style publish while the gate is closed, and the way back */
static void gt_publish_comark(void)
{
    gc_switch(GC_MARK_ROOTS);
    gc_switch(GC_CO_MARK);
}

static void gt_back_to_done(void)
{
    gc_switch(GC_REMARK);
    gc_switch(GC_SWEEP);
    gc_switch(GC_DONE);
}

static int gt_relaxed_phase(void)
{
    return (int)atomic_load_explicit(&gc.state, memory_order_relaxed);
}

/* the resumed mutator's FIRST heap work: two small allocations and one
 * reference store, recording what the phase made of them */
static int gt_probe_color;
static size_t gt_probe_nb;
static uint32_t gt_probe_wb;

static void gt_resume_probe(void)
{
    Processor *p = &procs[proc_id];
    size_t nb0 = gc_nb_count(p->nb);
    uint32_t wb0 = p->wb->count;
    Node *a = new_node(sizeof(Node));
    Node *b = new_node(sizeof(Node));
    gc_wb_store_ptr((void **)&a->left, b);
    gt_probe_color = color_of(a);
    gt_probe_nb = gc_nb_count(p->nb) - nb0;
    gt_probe_wb = p->wb->count - wb0;
}

/* GC_CO_MARK: black, both registered new-black, the store recorded */
static int gt_probe_comark(void)
{
    return gt_probe_color == GC_COLOR_BLACK && gt_probe_nb == 2 && gt_probe_wb == 1;
}

/* GC_DONE: white, nothing registered, barrier off */
static int gt_probe_done(void)
{
    return gt_probe_color == GC_COLOR_WHITE && gt_probe_nb == 0 && gt_probe_wb == 0;
}

static void gt_wait_step(int s)
{
    while (atomic_load(&gt_step) < s) sched_yield();
}

static uint32_t gt_word(void) { return atomic_load(&gc.nstopped); }

/* HB-04: a mutator that tries to leave after the gate closed blocks until
 * it opens, and then sees every plain write the GC made while closed */
static void *gt_mutator(void *arg)
{
    (void)arg;
    hk_tid = 1;
    kl_enter_safepoint();
    atomic_store(&gt_step, 1);
    gt_wait_step(2);
    kl_leave_safepoint();
    gt_phase_seen = gt_relaxed_phase();
    gt_seen = gt_payload; /* no atomics: only the gate orders this read */
    gt_resume_probe();
    atomic_store(&gt_left, 1);
    return NULL;
}

static void gate_blocks_leave(void)
{
    child_ready();
    gc_stop(); /* no GC thread: this test is the GC side */
    pthread_t t;
    if (pthread_create(&t, NULL, gt_mutator, NULL)) _exit(30);
    gt_wait_step(1);
    gc_wait_stopped(1); /* the one mutator stopped: close */
    if (!(gt_word() & GC_GATE_CLOSED) || (gt_word() & GC_GATE_COUNT) != 1) _exit(31);
    atomic_store(&gt_step, 2); /* it now tries to leave */
    hk_wait_ge(&hk_leave_waits[1], 1); /* it observed CLOSED and waits */
    if (atomic_load(&gt_left)) _exit(32); /* left through a closed gate */
    gt_payload = 42; /* STW-time GC write */
    gt_publish_comark();
    gc_start_world();
    pthread_join(t, NULL);
    if (!atomic_load(&gt_left) || gt_seen != 42) _exit(33);
    if (gt_phase_seen != GC_CO_MARK) _exit(35);
    if (!gt_probe_comark()) _exit(36);
    gt_back_to_done();
    if (gt_word() != 0) _exit(34);
}

static void *gt_closer(void *arg)
{
    (void)arg;
    gc_wait_stopped(1);
    atomic_store(&gt_closed, 1);
    return NULL;
}

/* HB-03: a mutator that left before the close is not in the stop set; the
 * GC cannot close until it stops again */
static void gate_left_before_close(void)
{
    child_ready();
    gc_stop();
    kl_enter_safepoint();
    kl_leave_safepoint();
    pthread_t c;
    if (pthread_create(&c, NULL, gt_closer, NULL)) _exit(40);
    hk_wait_ge(&hk_close_waits, 1); /* closer saw the short count, waits */
    if (atomic_load(&gt_closed)) _exit(41); /* closed with nobody stopped */
    kl_enter_safepoint();
    pthread_join(c, NULL);
    if (!atomic_load(&gt_closed) || !(gt_word() & GC_GATE_CLOSED)) _exit(42);
    gc_start_world();
    kl_leave_safepoint();
    if (gt_word() != 0) _exit(43);
}

/* HB-07: 2000 close/open rounds against a mutator on ANOTHER thread that
 * enters and leaves once per round. It tries to leave only after a RELAXED
 * look shows the gate closed for its stop (no HB from that look), so its
 * leave must wait for the opening, and must then see exactly the plain
 * payload the GC wrote while closed; any HB gap shows as a wrong value. */
#define GT_ROUNDS 2000
static int gt_round_payload;
static _Atomic int gt_round_bad;
/* RELAXED round handshake: only pins one stop to one round. The payload HB
 * still comes from the gate alone (open -> leave, next enter -> next close). */
static _Atomic int gt_round_done;
/* RELAXED: round whose close the GC completed; replaces polling CLOSED,
 * which could miss a whole close/open window and deadlock the handshake */
static _Atomic int gt_round_closed;

static void *gt_round_mutator(void *arg)
{
    (void)arg;
    hk_tid = 1;
    for (int i = 1; i <= GT_ROUNDS; i++) {
        kl_enter_safepoint();
        hk_wait_ge(&gt_round_closed, i);
        kl_leave_safepoint();
        if (gt_round_payload != i) atomic_store_explicit(&gt_round_bad, i, memory_order_relaxed);
        atomic_store_explicit(&gt_round_done, i, memory_order_relaxed);
    }
    return NULL;
}

static void gate_many_cycles(void)
{
    child_ready();
    gc_stop();
    pthread_t t;
    if (pthread_create(&t, NULL, gt_round_mutator, NULL)) _exit(50);
    for (int i = 1; i <= GT_ROUNDS; i++) {
        gc_wait_stopped(1);
        if (gt_word() != (GC_GATE_CLOSED | 1)) _exit(51);
        /* snapshot first: spurious wakes may bump the hook more than once */
        int base = hk_get(&hk_leave_waits[1]);
        atomic_store_explicit(&gt_round_closed, i, memory_order_relaxed);
        hk_wait_ge(&hk_leave_waits[1], base + 1); /* its leave saw CLOSED */
        gt_round_payload = i;
        gc_start_world();
        hk_wait_ge(&gt_round_done, i); /* its stop of round i has left */
    }
    pthread_join(t, NULL);
    if (atomic_load(&gt_round_bad)) _exit(52);
    if (gt_word() != 0) _exit(53);
}

/* HB-07b: ONE stop spans N close/open cycles (legal: the count survives an
 * opening). The leave is released only in the last closed window and must
 * see the last payload. */
#define GT_SPAN 50
static int gt_span_payload;
static int gt_span_seen;
static _Atomic int gt_span_go;

static void *gt_span_mutator(void *arg)
{
    (void)arg;
    hk_tid = 1;
    kl_enter_safepoint();
    while (!atomic_load_explicit(&gt_span_go, memory_order_relaxed)) sched_yield();
    kl_leave_safepoint();
    gt_span_seen = gt_span_payload;
    return NULL;
}

static void gate_one_stop_many_cycles(void)
{
    child_ready();
    gc_stop();
    pthread_t t;
    if (pthread_create(&t, NULL, gt_span_mutator, NULL)) _exit(54);
    for (int k = 1; k <= GT_SPAN; k++) {
        gc_wait_stopped(1);
        if (gt_word() != (GC_GATE_CLOSED | 1)) _exit(55);
        gt_span_payload = k;
        if (k == GT_SPAN) {
            atomic_store_explicit(&gt_span_go, 1, memory_order_relaxed);
            hk_wait_ge(&hk_leave_waits[1], 1); /* it saw CLOSED and waits */
        }
        gc_start_world();
    }
    pthread_join(t, NULL);
    if (gt_span_seen != GT_SPAN) _exit(56);
    if (gt_word() != 0) _exit(57);
}

/* HB-10: three P stop, the gate closes, all three then try to leave at once;
 * none passes the closed gate (each is seen waiting), all see the GC's plain
 * write, and the count returns to 0 */
static int gt_multi_seen[4];

static void *gt_multi(void *arg)
{
    hk_tid = (int)(intptr_t)arg;
    kl_enter_safepoint();
    while (!(atomic_load_explicit(&gc.nstopped, memory_order_relaxed) & GC_GATE_CLOSED))
        sched_yield();
    kl_leave_safepoint();
    gt_multi_seen[hk_tid] = gt_payload;
    atomic_fetch_add(&gt_left, 1);
    return NULL;
}

static void gate_multi_leave(void)
{
    child_ready();
    gc_stop();
    pthread_t t[3];
    for (int i = 0; i < 3; i++) {
        if (pthread_create(&t[i], NULL, gt_multi, (void *)(intptr_t)(i + 1))) _exit(60);
    }
    gc_wait_stopped(3);
    for (int i = 1; i <= 3; i++) hk_wait_ge(&hk_leave_waits[i], 1);
    if (atomic_load(&gt_left) != 0) _exit(61);
    gt_payload = 7;
    gc_start_world();
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    for (int i = 1; i <= 3; i++) {
        if (gt_multi_seen[i] != 7) _exit(62);
    }
    if (gt_word() != 0) _exit(63);
}

/* HB-12a: futex wake-ups that do not open the gate are spurious for a
 * leaver: it re-checks, sees CLOSED again and keeps waiting */
static void gate_spurious_wake(void)
{
    child_ready();
    gc_stop();
    pthread_t t;
    if (pthread_create(&t, NULL, gt_mutator, NULL)) _exit(70);
    gt_wait_step(1);
    gc_wait_stopped(1);
    atomic_store(&gt_step, 2);
    /* a wake may land before the leaver reaches futex_wait and be lost, so
     * keep waking until it re-observes CLOSED (the hook count advances) */
    hk_wait_ge(&hk_leave_waits[1], 1);
    for (int k = 2; k <= 6; k++) {
        while (hk_get(&hk_leave_waits[1]) < k) {
            futex_wake_all(&gc.nstopped); /* wake without opening */
            sched_yield();
        }
    }
    if (atomic_load(&gt_left)) _exit(71);
    gt_payload = 43;
    gc_start_world();
    pthread_join(t, NULL);
    if (gt_seen != 43 || gt_word() != 0) _exit(72);
    if (!gt_probe_done()) _exit(73);
}

/* HB-12b / HB-01: the real SIGSEGV path. The mutator only polls; the GC
 * can close only once the fault parked it in safepoint_slow. Its resumed
 * plain read is ordered by the gate alone. */
static _Atomic int gt_fault_done;
static int gt_fault_seen;

static void *gt_poller(void *arg)
{
    (void)arg;
    for (;;) {
        kl_safepoint_poll();
        if (atomic_load_explicit(&gt_fault_done, memory_order_relaxed)) break;
    }
    gt_phase_seen = gt_relaxed_phase();
    gt_fault_seen = gt_payload;
    gt_resume_probe();
    return NULL;
}

static void gate_fault_path(void)
{
    child_ready();
    gc_stop();
    safepoint_init(); /* gc_stop removed the SIGSEGV handler */
    pthread_t t;
    if (pthread_create(&t, NULL, gt_poller, NULL)) _exit(80);
    gc_stop_world();
    gc_wait_stopped(1); /* only reachable through the fault */
    gt_payload = 44;
    gt_publish_comark();
    atomic_store_explicit(&gt_fault_done, 1, memory_order_relaxed);
    gc_start_world();
    pthread_join(t, NULL);
    if (gt_fault_seen != 44 || gt_word() != 0) _exit(81);
    if (gt_phase_seen != GC_CO_MARK) _exit(82);
    if (!gt_probe_comark()) _exit(83);
    gt_back_to_done();
}

/* HB-11 / HB-06: a ticket waiter of cycle 1 is paused right after unlocking
 * (still counted stopped) while cycle 2 closes the gate and takes gc.lock in
 * its STW: no deadlock, and each requester gets its own cycle's result. */
static size_t gt_ticket_cycles;

static void *gt_requester(void *arg)
{
    (void)arg;
    hk_tid = 1;
    proc_id = 0;
    gc_alloc_bytes(LARGE); /* garbage for cycle 1 */
    size_t freed = gc_collect();
    /* plain STW-time writes of the LATER cycle 2, ordered by the gated leave */
    gt_ticket_cycles = gc.stats.collections;
    gt_phase_seen = gt_relaxed_phase();
    gt_resume_probe();
    return (void *)(intptr_t)freed;
}

static void ticket_resume_across_cycle(void)
{
    nmutators = 2;
    child_ready();
    proc_id = 1;
    atomic_store_explicit(&hk_ticket_on, 1, memory_order_relaxed);
    kl_enter_safepoint(); /* P1 counted stopped for cycle 1 */
    pthread_t r;
    if (pthread_create(&r, NULL, gt_requester, NULL)) _exit(90);
    hk_wait_ge(&hk_ticket_reached, 1); /* cycle 1 done, waiter paused */
    kl_leave_safepoint();
    gc_alloc_bytes(LARGE);
    gc_alloc_bytes(LARGE); /* garbage for cycle 2 */
    /* cycle 2's close releases the waiter and stays closed until it waits */
    atomic_store_explicit(&hk_closed_on, 1, memory_order_relaxed);
    size_t mine = gc_collect(); /* the paused waiter still counts as stopped */
    if (hk_get(&hk_leave_waits[1]) < 1) _exit(91);
    void *theirs;
    pthread_join(r, &theirs);
    if ((size_t)(intptr_t)theirs != 1 || mine != 2) _exit(92);
    if (gt_ticket_cycles != 2 || gt_phase_seen != GC_DONE) _exit(94);
    if (!gt_probe_done()) _exit(98);
    if (gt_word() != 0) _exit(93);
}

/* 10B: the real CMS cycle overlaps a running mutator. The GC thread is held
 * between STW-1 and co-mark until P1 has allocated and stored while the
 * world is resumed in GC_CO_MARK; the cycle then finishes with VERIFY. */
static _Atomic int gt_cms_stop;

static void *gt_cms_mutator(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    gt_phase_seen = gt_relaxed_phase();
    gt_resume_probe(); /* runs while the GC thread is parked mid-cycle */
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

static void cms_real_overlap(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, gt_cms_mutator, NULL)) _exit(100);
    size_t v0 = gc.stats.cms_cycles;
    gc_alloc_bytes(LARGE); /* garbage */
    size_t freed = gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t, NULL);
    if (gt_phase_seen != GC_CO_MARK || !gt_probe_comark()) _exit(101);
    if (gc.stats.cms_cycles != v0 + 1) _exit(102);
    if (freed < 1 || gc_phase() != GC_DONE || gt_word() != 0) _exit(103);
    if (atomic_load(&gc.force_full)) _exit(104);
}

/* 10B fallbacks inside a real overlap window. mode 1: a barrier buffer
 * exhaustion (force_full set by the running mutator); mode 2: a pressure
 * request registered by the running mutator, merged into this cycle. */
static int gt_cms_mode;
static size_t gt_cms_theirs;
static int gt_cms_exhaust_ok;

static WBBuffer *wbq_filled_head(void);
static WBBuffer *wbq_free_head(void);

/* 10C.5 F2: perm root -> A (old small) -> B (new black) -> C (new black
 * large); D new black unreachable, E old unreachable. Built by P1 inside the
 * co-mark window; the free hook decides death, no freed slot is read. */
static Node *gt_f2_root, *gt_f2_a, *gt_f2_b, *gt_f2_c;
static void *gt_f2_d, *gt_f2_e;
static int gt_f2_mc_seen; /* P1 held a non-empty mc.cur[] in the window */

static void gt_f2_build(void)
{
    gt_f2_b = watch(new_node(sizeof(Node)));
    gt_f2_c = watch(new_node(LARGE));
    gt_f2_d = watch(new_node(sizeof(Node)));
    gc_wb_store_ptr((void **)&gt_f2_b->left, gt_f2_c);
    gc_wb_store_ptr((void **)&gt_f2_a->left, gt_f2_b);
    int seen = 0;
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) {
        if (procs[proc_id].mc.cur[sc]) seen = 1;
    }
    gt_f2_mc_seen = seen;
}

/* driver, before the cycle: the root, A and the old garbage E */
static void gt_f2_setup(void)
{
    static GCHooks hooks = { .on_free = on_free };
    gc_set_hooks(&hooks);
    watch_reset();
    gt_f2_root = new_perm_node(1);
    gt_f2_a = watch(new_node(sizeof(Node)));
    gt_f2_root->left = (Object *)gt_f2_a;
    gt_f2_e = watch(new_node(sizeof(Node)));
}

/* driver, after the fallback cycle */
static int gt_f2_ok(void)
{
    if (was_freed(gt_f2_a) || was_freed(gt_f2_b) || was_freed(gt_f2_c)) return 0;
    if (was_freed(gt_f2_d) != 1 || was_freed(gt_f2_e) != 1) return 0;
    if (gt_f2_root->left != (Object *)gt_f2_a) return 0;
    if (gt_f2_a->left != (Object *)gt_f2_b || gt_f2_b->left != (Object *)gt_f2_c) return 0;
    if (color_of(gt_f2_a) != GC_COLOR_WHITE || color_of(gt_f2_b) != GC_COLOR_WHITE) return 0;
    return color_of(gt_f2_c) == GC_COLOR_WHITE && wsdq_size(&gc.gray_dq) == 0;
}

static void *gt_cms_fallback(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    gt_resume_probe();
    gt_f2_build();
    if (gt_cms_mode == 1) {
        /* the real exhaustion path: fill the P's buffer, the free pool is
         * empty and the replacement malloc fails -> gc_wb_push sets force_full */
        Processor *p = &procs[proc_id];
        Node *h = new_node(sizeof(Node));
        Node *v1 = new_node(sizeof(Node));
        Node *v2 = new_node(sizeof(Node));
        atomic_store_explicit(&gc_wb_test_fail_alloc, 1, memory_order_relaxed);
        while (p->wb->count < GC_WB_CAP) gc_wb_store_ptr((void **)&h->left, v1);
        WBBuffer *full = p->wb;
        /* overflow with a distinct value: the field store must still land */
        gc_wb_store_ptr((void **)&h->left, v2);
        atomic_store_explicit(&gc_wb_test_fail_alloc, 0, memory_order_relaxed);
        gt_cms_exhaust_ok = atomic_load(&gc.force_full) && p->wb == full &&
                            full->count == GC_WB_CAP && !wbq_filled_head() &&
                            full->entries[GC_WB_CAP - 1] == (void *)v1 &&
                            h->left == (Object *)v2;
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    } else if (gt_cms_mode == 3) {
        /* 10C B2, the real NB failure path: fill the tail chunk, then the
         * next black allocation needs a new chunk whose malloc fails ->
         * gc_nb_push sets force_full; the object itself is still allocated
         * black, only its registration is dropped. A later allocation
         * (force_full already set) registers nothing and does not wait. */
        Processor *p = &procs[proc_id];
        while (p->nb->tail->count < GC_NB_CAP) new_node(sizeof(Node));
        size_t n0 = gc_nb_count(p->nb);
        atomic_store_explicit(&gc_nb_test_fail_alloc, 1, memory_order_relaxed);
        Node *x = new_node(sizeof(Node));
        atomic_store_explicit(&gc_nb_test_fail_alloc, 0, memory_order_relaxed);
        Node *y = new_node(sizeof(Node)); /* chunk malloc would succeed now */
        gt_cms_exhaust_ok = atomic_load(&gc.force_full) && gc_nb_count(p->nb) == n0 &&
                            color_of(x) == GC_COLOR_BLACK && color_of(y) == GC_COLOR_BLACK;
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    } else {
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
        gt_cms_theirs = gc_collect_request(1); /* before STW-2: this batch */
    }
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

/* 10C.5 R1: batch / phase / temporary state only; unlike gt_batches_clean
 * it accepts non-zero cumulative fallback counters */
static int gt_batch_state_clean(void)
{
    pthread_mutex_lock(&gc.lock);
    int ok = gc.done == gc.requests && gc.cutoff == gc.done && !gc.pressure_pending;
    for (int i = 0; i < kl_p_count(); i++) {
        if (procs[i].gc_request.ticket || procs[i].gc_request.freed) ok = 0;
        if (procs[i].wb && procs[i].wb->count) ok = 0;
        if (procs[i].nb && gc_nb_count(procs[i].nb)) ok = 0;
    }
    pthread_mutex_unlock(&gc.lock);
    if (wsdq_size(&gc.gray_dq) || gc.wbq.filled_head) ok = 0;
    return ok && gc_phase() == GC_DONE && gt_word() == 0 && !atomic_load(&gc.force_full);
}

static void cms_fallback_run(int mode)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    gt_cms_mode = mode;
    proc_id = 0;
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    size_t pf = gc.stats.pressure_fallbacks, bf = gc.stats.buffer_fallbacks;
    size_t v0 = gc.stats.cms_cycles, c0 = gc.stats.collections;
    gt_f2_setup();
    pthread_t t;
    if (pthread_create(&t, NULL, gt_cms_fallback, NULL)) _exit(110);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t, NULL);
    if (!gt_probe_comark()) _exit(111);
    /* 10C.5 F1-F3 */
    if (hk_fb_calls[0] != 1 || hk_fb_calls[1] != 1) _exit(140);
    if (!gt_f2_mc_seen || !hk_fb_mc_empty) _exit(141); /* F3 */
    if (!hk_fb_clean || !gt_batch_state_clean()) _exit(142); /* F1 */
    if (!gt_f2_ok()) _exit(143);                             /* F2 */
    if (mode != 2 && !gt_cms_exhaust_ok) _exit(110);
    if (gc.stats.cms_cycles != v0 + 1 || gc.stats.collections != c0 + 1) _exit(112);
    if (mode != 2 && (gc.stats.buffer_fallbacks != bf + 1 || gc.stats.pressure_fallbacks != pf))
        _exit(113);
    if (mode == 2 && (gc.stats.pressure_fallbacks != pf + 1 || gc.stats.buffer_fallbacks != bf))
        _exit(114);
    if (mode == 2 && gt_cms_theirs != mine) _exit(115); /* merged: same cycle */
    if (mine < 1 || atomic_load(&gc.force_full) || gc.pressure_pending) _exit(116);
    if (gc_phase() != GC_DONE || gt_word() != 0) _exit(117);
    /* next CMS cycle is normal again */
    atomic_store_explicit(&hk_comark_on, 0, memory_order_relaxed);
    nmutators = 1;
    gc_collect();
    if (gc.stats.cms_cycles != v0 + 2) _exit(118);
    if (gc.stats.buffer_fallbacks + gc.stats.pressure_fallbacks != bf + pf + 1) _exit(119);
}

/* 10C.5 F4: one round; mode 0 normal, 1 WB / 2 pressure / 3 NB fallback.
 * Returns 0 or a failure code. Counter deltas exact per round. */
static int gt_f4_round(int mode)
{
    size_t pf = gc.stats.pressure_fallbacks, bf = gc.stats.buffer_fallbacks;
    size_t v0 = gc.stats.cms_cycles, c0 = gc.stats.collections;
    if (mode == 0) {
        nmutators = 1;
        atomic_store_explicit(&hk_comark_on, 0, memory_order_relaxed);
        gc_alloc_bytes(LARGE); /* unreachable: this round's garbage */
        if (gc_collect() < 1) return 1;
        if (gc.stats.buffer_fallbacks != bf || gc.stats.pressure_fallbacks != pf) return 2;
    } else {
        nmutators = 2;
        gt_cms_mode = mode;
        gt_cms_exhaust_ok = 0;
        hk_fb_calls[0] = 0;
        hk_fb_calls[1] = 0;
        atomic_store_explicit(&gt_cms_stop, 0, memory_order_relaxed);
        atomic_store_explicit(&hk_comark_reached, 0, memory_order_relaxed);
        atomic_store_explicit(&hk_comark_go, 0, memory_order_relaxed);
        atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
        gt_f2_setup();
        pthread_t t;
        if (pthread_create(&t, NULL, gt_cms_fallback, NULL)) return 3;
        gc_alloc_bytes(LARGE);
        size_t mine = gc_collect();
        atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
        pthread_join(t, NULL);
        atomic_store_explicit(&hk_comark_on, 0, memory_order_relaxed);
        if (mine < 1 || hk_fb_calls[0] != 1 || hk_fb_calls[1] != 1) return 4;
        if (!hk_fb_mc_empty || !hk_fb_clean || !gt_f2_ok()) return 5;
        if (mode != 2 && !gt_cms_exhaust_ok) return 6;
        if (mode == 2) {
            if (gt_cms_theirs != mine) return 7;
            if (gc.stats.pressure_fallbacks != pf + 1 || gc.stats.buffer_fallbacks != bf) return 8;
        } else {
            if (gc.stats.buffer_fallbacks != bf + 1 || gc.stats.pressure_fallbacks != pf) return 9;
        }
    }
    if (gc.stats.cms_cycles != v0 + 1 || gc.stats.collections != c0 + 1) return 10;
    if (!gt_batch_state_clean()) return 11;
    return 0;
}

static void cms_fallback_alternate(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    static const int seq[] = { 0, 1, 0, 2, 0, 3 };
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 6; i++) {
            int rc = gt_f4_round(seq[i]);
            if (rc) _exit(150 + rc);
        }
    }
    if (gc.stats.buffer_fallbacks != 6 || gc.stats.pressure_fallbacks != 3) _exit(149);
}

/* 10C.5 F5: cycle N falls back on WB exhaustion; at N's publish pause
 * (cutoff sealed) P1 registers a pressure request. N must not consume it;
 * N+1 is a pressure fallback with its own freed count; N+2 is clean. */
static size_t gt_f5_freed;
static int gt_done_ge(uint64_t v);

static void *gt_f5_thread(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    Node *h = new_node(sizeof(Node));
    Node *v1 = new_node(sizeof(Node));
    atomic_store_explicit(&gc_wb_test_fail_alloc, 1, memory_order_relaxed);
    while (p->wb->count < GC_WB_CAP) gc_wb_store_ptr((void **)&h->left, v1);
    gc_wb_store_ptr((void **)&h->left, v1);
    atomic_store_explicit(&gc_wb_test_fail_alloc, 0, memory_order_relaxed);
    gt_cms_exhaust_ok = atomic_load(&gc.force_full);
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    while (!hk_get(&hk_pub_reached)) kl_safepoint_poll();
    gc_alloc_bytes(LARGE);
    gc_alloc_bytes(LARGE); /* GC_DONE garbage of N+1 only */
    gt_f5_freed = gc_collect_request(1);
    return NULL;
}

static void cms_fallback_pressure_interleave(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_pub_need, 2, memory_order_relaxed);
    atomic_store_explicit(&hk_pub_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_pubd_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, gt_f5_thread, NULL)) _exit(160);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect(); /* cycle N */
    if (mine < 1 || !gt_cms_exhaust_ok) _exit(161);
    /* N's cutoff sealed at 1, the pressure ticket 2 already registered */
    if (hk_pub_cutoff != 1 || hk_pub_done != 0 || hk_pub_reqs != 2) _exit(162);
    /* right after N's publish: ticket 2 untouched, no result written */
    if (hk_pubd_done != 1 || hk_pubd_cutoff != 1 || hk_pubd_reqs != 2 || hk_pubd_t1 != 2 ||
        hk_pubd_f1 != 0)
        _exit(171);
    while (!gt_done_ge(2)) kl_safepoint_poll(); /* N+1 */
    pthread_join(t, NULL);
    atomic_store_explicit(&hk_comark_on, 0, memory_order_relaxed);
    if (gt_f5_freed != 2) _exit(163);
    if (gc.stats.cms_cycles != v0 + 2) _exit(164);
    if (gc.stats.buffer_fallbacks != 1 || gc.stats.pressure_fallbacks != 1) _exit(165);
    if (hk_fb_calls[0] != 2 || hk_fb_calls[1] != 2) _exit(166);
    if (!gt_batch_state_clean()) _exit(167);
    nmutators = 1;
    gc_collect(); /* N+2: normal */
    if (gc.stats.cms_cycles != v0 + 3) _exit(168);
    if (gc.stats.buffer_fallbacks != 1 || gc.stats.pressure_fallbacks != 1) _exit(169);
    if (hk_fb_calls[0] != 2 || !gt_batch_state_clean()) _exit(170);
}

/* 10C.5 B4: OOM reached through a real CMS cycle, not at startup. The
 * pre-OOM checks exit non-abort on failure, so only the panic passes. */
static const char gt_oom_msg[] = "gc: out of memory";

static void die_cms_tiny_heap_oom(void)
{
    nmutators = 1;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    gc_alloc_bytes(LARGE);
    gc_collect();
    if (gc.stats.cms_cycles != v0 + 1) _exit(171);
    gc.max_size = gc_used_total() + 64;
    gc.trigger = gc.max_size;
    expect_abort();
    gc_alloc_bytes(LARGE); /* pressure CMS cycle, then the OOM panic */
    _exit(172);
}

/* 10B: a ticket waiter of CMS cycle 1 is paused after unlocking while CMS
 * cycle 2 runs (STW-1, overlap, STW-2). It still gets cycle 1's result;
 * the driver gets cycle 2's. It resumes in cycle 2's overlap or after it. */
static void *gt_cms_requester(void *arg)
{
    (void)arg;
    hk_tid = 1;
    proc_id = 0;
    gc_alloc_bytes(LARGE);
    size_t freed = gc_collect();
    gt_phase_seen = gt_relaxed_phase();
    gt_resume_probe();
    /* still a participant: stay at safepoints until cycle 2 is over */
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return (void *)(intptr_t)freed;
}

static void cms_ticket_across_cycle(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 1;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_ticket_on, 1, memory_order_relaxed);
    kl_enter_safepoint(); /* P1 counted stopped through cycle 1 */
    pthread_t r;
    if (pthread_create(&r, NULL, gt_cms_requester, NULL)) _exit(120);
    hk_wait_ge(&hk_ticket_reached, 1); /* cycle 1 done, waiter paused */
    kl_leave_safepoint();
    gc_alloc_bytes(LARGE);
    gc_alloc_bytes(LARGE); /* two garbage blocks: cycle 2 frees 2 */
    atomic_store_explicit(&hk_closed_on, 1, memory_order_relaxed);
    size_t mine = gc_collect(); /* cycle 2: the paused waiter counts stopped */
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    if (hk_get(&hk_leave_waits[1]) < 1) _exit(121);
    void *theirs;
    pthread_join(r, &theirs);
    if ((size_t)(intptr_t)theirs != 1 || mine != 2) _exit(122);
    if (gc.stats.cms_cycles != v0 + 2) _exit(123);
    if (gt_phase_seen == GC_CO_MARK) {
        if (!gt_probe_comark()) _exit(124);
    } else if (gt_phase_seen == GC_DONE) {
        if (!gt_probe_done()) _exit(125);
    } else {
        _exit(126);
    }
    if (gc_phase() != GC_DONE || gt_word() != 0) _exit(127);
}

/*---------------------------------------------------------------------------+
 |   10C.3 C2-C6: result slots and request batches, real CMS cycles          |
 +---------------------------------------------------------------------------*/

/* common end state: every batch published and consumed, gate open */
static int gt_batches_clean(void)
{
    pthread_mutex_lock(&gc.lock);
    int ok = gc.done == gc.requests && gc.cutoff == gc.done && !gc.pressure_pending;
    for (int i = 0; i < kl_p_count(); i++) {
        if (procs[i].gc_request.ticket || procs[i].gc_request.freed) ok = 0;
    }
    pthread_mutex_unlock(&gc.lock);
    if (gc.stats.buffer_fallbacks || gc.stats.pressure_fallbacks) ok = 0;
    return ok && gc_phase() == GC_DONE && gt_word() == 0 && !atomic_load(&gc.force_full);
}

static int gt_slot_is(int pid, uint64_t ticket, size_t freed)
{
    pthread_mutex_lock(&gc.lock);
    int ok = procs[pid].gc_request.ticket == ticket && procs[pid].gc_request.freed == freed;
    pthread_mutex_unlock(&gc.lock);
    return ok;
}

static int gt_done_ge(uint64_t v)
{
    pthread_mutex_lock(&gc.lock);
    int ok = gc.done >= v;
    pthread_mutex_unlock(&gc.lock);
    return ok;
}

/* a requester; hk_pre_on[tid] pauses it before consuming */
typedef struct {
    int tid, pid, garbage;
    _Atomic int *enter_go; /* NULL: request at once; else stop, wait, leave */
    _Atomic int entered;
} GtReq;

static void *gt_req_main(void *arg)
{
    GtReq *r = arg;
    hk_tid = r->tid;
    proc_id = r->pid;
    if (r->enter_go) {
        kl_enter_safepoint(); /* counted stopped for the earlier cycles */
        atomic_store_explicit(&r->entered, 1, memory_order_relaxed);
        while (!atomic_load_explicit(r->enter_go, memory_order_relaxed)) sched_yield();
        kl_leave_safepoint();
    }
    for (int i = 0; i < r->garbage; i++) gc_alloc_bytes(LARGE);
    return (void *)(intptr_t)gc_collect();
}

/* C2: P0's cycle-1 result stays unconsumed while cycle 2 completes */
static void cms_unconsumed_two_cycles(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 1;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_pre_on[1], 1, memory_order_relaxed);
    kl_enter_safepoint(); /* P1 counted stopped through cycle 1 */
    GtReq a = { .tid = 1, .pid = 0, .garbage = 1 };
    pthread_t ta;
    if (pthread_create(&ta, NULL, gt_req_main, &a)) _exit(170);
    hk_wait_ge(&hk_pre_reached[1], 1); /* cycle 1 published, P0 not consumed */
    if (!gt_slot_is(0, 1, 1)) _exit(171);
    kl_leave_safepoint();
    gc_alloc_bytes(LARGE);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect(); /* cycle 2: paused P0 still counts stopped */
    if (mine != 2) _exit(172);
    if (!gt_slot_is(0, 1, 1)) _exit(173); /* outside (done, cutoff]: untouched */
    atomic_store_explicit(&hk_pre_go[1], 1, memory_order_relaxed);
    void *theirs;
    pthread_join(ta, &theirs);
    if ((size_t)(intptr_t)theirs != 1) _exit(174);
    if (gc.stats.cms_cycles != v0 + 2) _exit(175);
    if (!gt_batches_clean()) _exit(176);
}

/* C3: two unconsumed slots (cycles 1 and 2) survive cycle 3, consumed in
 * reverse order */
static _Atomic int gt_c3_go;

static void cms_unconsumed_three_cycles(void)
{
    nmutators = 3;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 2;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_pre_on[1], 1, memory_order_relaxed);
    atomic_store_explicit(&hk_pre_on[2], 1, memory_order_relaxed);
    kl_enter_safepoint(); /* P2 counted stopped through cycles 1 and 2 */
    GtReq b = { .tid = 2, .pid = 1, .garbage = 2, .enter_go = &gt_c3_go };
    GtReq a = { .tid = 1, .pid = 0, .garbage = 1 };
    pthread_t tb, ta;
    if (pthread_create(&tb, NULL, gt_req_main, &b)) _exit(180);
    hk_wait_ge(&b.entered, 1); /* P1 counted stopped through cycle 1 */
    if (pthread_create(&ta, NULL, gt_req_main, &a)) _exit(180);
    hk_wait_ge(&hk_pre_reached[1], 1); /* cycle 1 published, P0 paused */
    if (!gt_slot_is(0, 1, 1)) _exit(181);
    atomic_store_explicit(&gt_c3_go, 1, memory_order_relaxed);
    hk_wait_ge(&hk_pre_reached[2], 1); /* cycle 2 published, P1 paused */
    if (!gt_slot_is(0, 1, 1) || !gt_slot_is(1, 2, 2)) _exit(182);
    kl_leave_safepoint();
    for (int i = 0; i < 3; i++) gc_alloc_bytes(LARGE);
    size_t mine = gc_collect(); /* cycle 3 */
    if (mine != 3) _exit(183);
    if (!gt_slot_is(0, 1, 1) || !gt_slot_is(1, 2, 2)) _exit(184);
    void *rb, *ra;
    atomic_store_explicit(&hk_pre_go[2], 1, memory_order_relaxed);
    pthread_join(tb, &rb);
    if ((size_t)(intptr_t)rb != 2 || !gt_slot_is(0, 1, 1)) _exit(185);
    atomic_store_explicit(&hk_pre_go[1], 1, memory_order_relaxed);
    pthread_join(ta, &ra);
    if ((size_t)(intptr_t)ra != 1) _exit(186);
    if (gc.stats.cms_cycles != v0 + 3) _exit(187);
    if (!gt_batches_clean()) _exit(188);
}

/* C4: P1 and P2 request inside P0's CO_MARK window: one batch, one cycle,
 * three tickets, the same freed */
static void *gt_comark_requester(void *arg)
{
    int pid = (int)(intptr_t)arg;
    hk_tid = pid + 1;
    proc_id = pid;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    if (gt_relaxed_phase() != GC_CO_MARK) _exit(195); /* fail fast, not a timeout */
    return (void *)(intptr_t)gc_collect();
}

static void cms_multi_request_same_batch(void)
{
    nmutators = 3;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    /* the GC thread holds CO_MARK until all three tickets exist */
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_need_reqs, 3, memory_order_relaxed);
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    pthread_t t[2];
    for (int i = 0; i < 2; i++) {
        if (pthread_create(&t[i], NULL, gt_comark_requester, (void *)(intptr_t)(i + 1)))
            _exit(190);
    }
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    for (int i = 0; i < 2; i++) {
        void *r;
        pthread_join(t[i], &r);
        if ((size_t)(intptr_t)r != mine) _exit(191);
    }
    if (mine != 1) _exit(192);
    if (gc.stats.cms_cycles != v0 + 1 || gc.requests != 3) _exit(193);
    if (!hk_snap_ok(3)) _exit(196); /* three distinct tickets, all stopped */
    if (!gt_batches_clean()) _exit(194);
}

/* C5: a request registered after STW-2's cutoff (world resumed, batch
 * sealed, not yet published) belongs to the next cycle */
static void *gt_late_requester(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_pub_reached)) kl_safepoint_poll();
    gc_alloc_bytes(LARGE);
    gc_alloc_bytes(LARGE); /* allocated in GC_DONE: garbage of cycle 2 */
    return (void *)(intptr_t)gc_collect();
}

static void cms_ticket_cutoff_boundary(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_pub_need, 2, memory_order_relaxed);
    atomic_store_explicit(&hk_pub_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_pubd_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, gt_late_requester, NULL)) _exit(200);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect(); /* cycle 1 */
    if (mine != 1) _exit(201);
    /* at the pause: cutoff sealed at 1, ticket 2 registered, nothing published */
    if (hk_pub_cutoff != 1 || hk_pub_done != 0 || hk_pub_reqs != 2) _exit(202);
    /* right after cycle 1's publish: done 1, ticket 2 still pending */
    if (hk_pubd_done != 1 || hk_pubd_cutoff != 1 || hk_pubd_reqs != 2 || hk_pubd_t1 != 2 ||
        hk_pubd_f1 != 0)
        _exit(206);
    /* cycle 2 needs P0 at a safepoint: keep polling until it is published */
    while (!gt_done_ge(2)) kl_safepoint_poll();
    void *r;
    pthread_join(t, &r);
    if ((size_t)(intptr_t)r != 2) _exit(203);
    if (gc.stats.cms_cycles != v0 + 2 || gc.requests != 2) _exit(204);
    if (!gt_batches_clean()) _exit(205);
}

/* C6: every P waits on a ticket at once; the GC thread alone finishes. The
 * GC holds CO_MARK until all n tickets exist, so they form one batch. */
static int gt_c6_n;

static void *gt_c6_requester(void *arg)
{
    int pid = (int)(intptr_t)arg;
    hk_tid = pid;
    proc_id = pid;
    return (void *)(intptr_t)gc_collect();
}

static void cms_all_waiting(void)
{
    int n = gt_c6_n;
    nmutators = n;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    gc_alloc_bytes(LARGE);
    atomic_store_explicit(&hk_need_reqs, n, memory_order_relaxed);
    pthread_t t[MAX_PROCS];
    for (int i = 1; i < n; i++) {
        if (pthread_create(&t[i], NULL, gt_c6_requester, (void *)(intptr_t)i)) _exit(210);
    }
    size_t mine = gc_collect();
    for (int i = 1; i < n; i++) {
        void *r;
        pthread_join(t[i], &r);
        if ((size_t)(intptr_t)r != mine) _exit(211);
    }
    if (mine != 1) _exit(212);
    if (gc.stats.cms_cycles != v0 + 1 || gc.requests != (uint64_t)n) _exit(213);
    if (!hk_snap_ok(n)) _exit(215); /* all n stopped on distinct tickets */
    if (!gt_batches_clean()) _exit(214);
}

static void cms_all_waiting_2(void)
{
    gt_c6_n = 2;
    cms_all_waiting();
}

static void cms_all_waiting_4(void)
{
    gt_c6_n = 4;
    cms_all_waiting();
}

static void cms_all_waiting_8(void)
{
    gt_c6_n = 8;
    cms_all_waiting();
}

/*---------------------------------------------------------------------------+
 |   10C.4 D1-D2: thread exit and exit-door races, real CMS cycles           |
 +---------------------------------------------------------------------------*/

/* A worker leaves like m_main: it joins the stop set once and its thread
 * ends; the count stays until the kl_m_stop rebalance (one leave per exited
 * worker, done by the driver after gc_quiesce). */
static _Atomic int gt_d1_exited;
static _Atomic int gt_d1_stw2; /* 1: leave inside the STW-2 request window */

static void *gt_d1_worker(void *arg)
{
    hk_tid = 0;
    proc_id = (int)(intptr_t)arg;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll(); /* STW-1 stops it */
    /* the GC is parked in the CO_MARK hook until the go below: the phase
     * cannot move on while this worker still runs */
    if (gt_relaxed_phase() != GC_CO_MARK) _exit(220);
    if (atomic_load_explicit(&gt_d1_stw2, memory_order_relaxed)) {
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
        /* no poll: the gate is requested, a poll would park this thread */
        while (!hk_get(&hk_stw2_reached)) sched_yield();
        if (gt_relaxed_phase() != GC_CO_MARK) _exit(228);
    }
    kl_enter_safepoint(); /* gone: counted stopped from now on */
    int k = atomic_fetch_add_explicit(&gt_d1_exited, 1, memory_order_relaxed) + 1;
    if (atomic_load_explicit(&gt_d1_stw2, memory_order_relaxed)) {
        atomic_store_explicit(&hk_stw2_go, 1, memory_order_relaxed);
    } else if (k == kl_p_count() - 1) {
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed); /* last one */
    }
    return NULL;
}

/* the kl_m_stop rebalance after the exit door closed (gc_quiesce is
 * idempotent: callers already closed it before joining) */
static void gt_d1_rebalance(int nexited)
{
    gc_quiesce();
    if (gt_word() != (uint32_t)nexited) _exit(221);
    for (int i = 0; i < nexited; i++) kl_leave_safepoint();
}

static void gt_d1_run(int n, int stw2)
{
    nmutators = n;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&gt_d1_stw2, stw2, memory_order_relaxed);
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    if (stw2) atomic_store_explicit(&hk_stw2_on, 1, memory_order_relaxed);
    pthread_t t[MAX_PROCS];
    for (int i = 1; i < n; i++) {
        if (pthread_create(&t[i], NULL, gt_d1_worker, (void *)(intptr_t)i)) _exit(222);
    }
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    if (mine != 1) _exit(223);
    if (atomic_load(&gt_d1_exited) != n - 1) _exit(224);
    if (gc.stats.cms_cycles != v0 + 1) _exit(225);
    /* the exited workers stay counted after the cycle, nothing else */
    if (gt_word() != (uint32_t)(n - 1)) _exit(226);
    /* production order: quiesce, then kl_m_stop joins and rebalances */
    gc_quiesce();
    for (int i = 1; i < n; i++) pthread_join(t[i], NULL);
    gt_d1_rebalance(n - 1);
    if (!gt_batches_clean()) _exit(227);
    gc_fini(); /* full teardown after the rebalance */
}

/* D1.1: one worker exits in a real GC_CO_MARK */
static void cms_worker_exit_comark(void) { gt_d1_run(2, 0); }

/* D1.2: one worker exits after STW-2 was requested, before it closed */
static void cms_worker_exit_stw2(void) { gt_d1_run(2, 1); }

/* D1.3: several workers exit in the same cycle */
static void cms_multi_worker_exit_4(void) { gt_d1_run(4, 0); }

static void cms_multi_worker_exit_8(void) { gt_d1_run(8, 0); }

/* D1.4: an exited worker's count spans two later CMS cycles */
static void cms_exited_worker_across_cycles(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    size_t v0 = gc.stats.cms_cycles;
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, gt_d1_worker, (void *)(intptr_t)1)) _exit(230);
    gc_alloc_bytes(LARGE);
    size_t f1 = gc_collect();
    if (f1 != 1 || gt_word() != 1) _exit(231);
    for (int k = 2; k <= 3; k++) {
        for (int i = 0; i < k; i++) gc_alloc_bytes(LARGE);
        size_t f = gc_collect(); /* the exited worker counts as stopped */
        if (f != (size_t)k) _exit(232);
        if (gt_word() != 1) _exit(233); /* neither doubled nor dropped */
    }
    if (gc.stats.cms_cycles != v0 + 3) _exit(234);
    gc_quiesce();
    pthread_join(t, NULL);
    gt_d1_rebalance(1);
    if (!gt_batches_clean()) _exit(235);
    gc_fini();
}

/* D2 exact refusal: the child's stderr goes to a pipe the PARENT drains
 * (no stderr capture or GC state read in the signal handler). The message is
 * printed only by the under-lock gc.quiesced branch, which panics before
 * gc_register_request, so a match also proves no ticket was registered. */
static const char gt_d2_msg[] = "gc: collection requested after gc_quiesce";

static int dies_with(void (*fn)(void), const char *msg)
{
    int fds[2];
    if (pipe(fds) != 0) return 0;
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return 0;
    }
    if (pid == 0) {
        alarm(10);
        close(fds[0]);
        dup2(fds[1], STDERR_FILENO);
        if (fds[1] != STDERR_FILENO) close(fds[1]);
        __failed_tests = 0;
        fn();
        if (__failed_tests) _exit(EXIT_FAILURE);
        _exit(0);
    }
    close(fds[1]);
    char buf[4096];
    size_t n = 0;
    for (;;) { /* drain to EOF before waitpid: a full pipe cannot block it */
        char tmp[512];
        ssize_t r = read(fds[0], tmp, sizeof(tmp));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        size_t k = (size_t)r;
        if (k > sizeof(buf) - 1 - n) k = sizeof(buf) - 1 - n;
        memcpy(buf + n, tmp, k);
        n += k;
    }
    close(fds[0]);
    buf[n] = '\0';
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) return 0;
    if (!WIFEXITED(st) || WEXITSTATUS(st) != CHILD_ABORTED) {
        printf("    child status 0x%x\n", st);
        return 0;
    }
    if (!strstr(buf, msg)) {
        printf("    abort without \"%s\"\n", msg);
        return 0;
    }
    return 1;
}

/* D2.1/D2.2: after a real CMS cycle, a requester passes the lock-free ready
 * check, then the exit door closes; the under-lock re-check refuses it */
static void die_cms_request_races_quiesce(void)
{
    nmutators = 1;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    gc_alloc_bytes(LARGE);
    if (gc_collect() != 1 || gc.stats.cms_cycles != 1) _exit(240);
    rq_cycles = gc.stats.collections;
    atomic_store_explicit(&hk_req_on, 1, memory_order_relaxed);
    pthread_t t;
    if (pthread_create(&t, NULL, rq_requester, NULL)) _exit(241);
    hk_wait_ge(&hk_req_reached, 1); /* past the ready check, no lock yet */
    no_p = 1;
    gc_quiesce();
    pthread_mutex_lock(&gc.lock);
    int clean = gc.requests == 1 && gc.done == 1 && !procs[0].gc_request.ticket;
    pthread_mutex_unlock(&gc.lock);
    if (!clean || gc.stats.collections != rq_cycles || gc.stats.cms_cycles != 1) _exit(242);
    hk_rej_reqs = 1;
    hk_rej_done = 1;
    hk_rej_cycles = rq_cycles;
    hk_rej_cms = 1;
    atomic_store_explicit(&hk_rej_on, 1, memory_order_relaxed);
    expect_reject_abort();
    /* release: publishes hk_rej_* to the requester's acquire */
    atomic_store_explicit(&hk_req_go, 1, memory_order_release);
    pthread_join(t, NULL);
    _exit(243); /* the requester returned instead of aborting */
}

/* D2.3: CMS quiescence after real cycles: idempotent, door stays closed */
static void cms_quiesce_after_cycles(void)
{
    nmutators = 1;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    for (int k = 1; k <= 2; k++) {
        for (int i = 0; i < k; i++) gc_alloc_bytes(LARGE);
        if (gc_collect() != (size_t)k) _exit(250);
    }
    if (gc.stats.cms_cycles != 2) _exit(251);
    gc_quiesce();
    gc_quiesce(); /* idempotent */
    if (!gc_quiesced() || atomic_load(&gc.ready)) _exit(252);
    if (!gt_batches_clean()) _exit(253);
    gc_fini();
}

static void die_cms_collect_after_quiesce(void)
{
    nmutators = 1;
    child_ready();
    gc.mode = GC_MODE_CMS;
    gc_alloc_bytes(LARGE);
    if (gc_collect() != 1) _exit(255);
    gc_quiesce();
    expect_abort();
    gc_collect();
}

static void die_cms_ready_after_quiesce(void)
{
    nmutators = 1;
    child_ready();
    gc.mode = GC_MODE_CMS;
    gc_alloc_bytes(LARGE);
    if (gc_collect() != 1) _exit(254);
    gc_quiesce();
    expect_abort();
    gc_ready();
}

/* 10B-R1: the GC thread does real concurrent work. P1, running in
 * GC_CO_MARK, stores 8 old white targets until its buffer fills and is
 * submitted; gc_co_mark consumes that buffer and grays the targets WHILE P1
 * still runs (the consumed hook waits for P1's ack). STW-2 then remarks and
 * VERIFY passes; the grayed targets survive. */
/* Shared WBQueue fields read from a mutator thread while the GC thread may
 * run: take the queue lock, the same lock production uses, so the read has
 * a real happens-before instead of relying on relaxed handshakes. */
static WBBuffer *wbq_filled_head(void)
{
    pthread_mutex_lock(&gc.wbq.lock);
    WBBuffer *b = gc.wbq.filled_head;
    pthread_mutex_unlock(&gc.wbq.lock);
    return b;
}

static WBBuffer *wbq_free_head(void)
{
    pthread_mutex_lock(&gc.wbq.lock);
    WBBuffer *b = gc.wbq.free_list;
    pthread_mutex_unlock(&gc.wbq.lock);
    return b;
}

static void *gt_cms_worker(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    Node *h = new_node(sizeof(Node)); /* black: allocated in CO_MARK */
    int i = 0;
    /* P-local switch detection: p->wb changes exactly when the full buffer
     * is submitted (no read of the shared queue) */
    WBBuffer *first = p->wb;
    /* bounded: exactly GC_WB_CAP + 1 stores must switch the buffer */
    for (; i < GC_WB_CAP + 1 && p->wb == first; i++) {
        gc_wb_store_ptr((void **)&h->left, hk_targets[i % HK_TARGETS]);
    }
    gt_cms_exhaust_ok = i == GC_WB_CAP + 1 && p->wb != first && p->wb->count == 1;
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    /* still running: poll until the GC thread has consumed the buffer */
    while (!atomic_load_explicit(&hk_consumed, memory_order_acquire)) kl_safepoint_poll();
    gt_phase_seen = gt_relaxed_phase();
    atomic_store_explicit(&hk_consumed_ack, 1, memory_order_release);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

static void cms_concurrent_consume(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    for (int i = 0; i < HK_TARGETS; i++) hk_targets[i] = new_node(sizeof(Node));
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_consumed_on, 1, memory_order_relaxed);
    size_t v0 = gc.stats.cms_cycles;
    size_t bf = gc.stats.buffer_fallbacks, pf = gc.stats.pressure_fallbacks;
    pthread_t t;
    if (pthread_create(&t, NULL, gt_cms_worker, NULL)) _exit(130);
    gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t, NULL);
    if (!gt_cms_exhaust_ok) _exit(131);
    if (hk_get(&hk_consumed_gray) != HK_TARGETS) _exit(132); /* grayed concurrently */
    if (gt_phase_seen != GC_CO_MARK) _exit(133); /* P1 ran during consumption */
    if (gc.stats.cms_cycles != v0 + 1) _exit(134);
    if (gc.stats.buffer_fallbacks != bf || gc.stats.pressure_fallbacks != pf) _exit(135);
    for (int i = 0; i < HK_TARGETS; i++) {
        if (color_of(hk_targets[i]) == 0) _exit(136); /* survived the sweep */
    }
    if (gc_phase() != GC_DONE || gt_word() != 0 || gc.wbq.filled_head) _exit(137);
}

static void cms_buffer_fallback(void) { cms_fallback_run(1); }
static void cms_pressure_fallback(void) { cms_fallback_run(2); }
static void cms_nb_fallback(void) { cms_fallback_run(3); }

/* 10C A4: three P resume at once from a real CMS STW-1. P1..P3 are stopped
 * through the active-stop path; the armed close hook holds STW-1's gate
 * closed until all three observed CLOSED and wait, so none passes the closed
 * gate. After the gate opens they all leave, observe GC_CO_MARK and do their
 * first heap work (black allocation registered, barrier on) while the GC
 * thread is parked in the co-mark window; the cycle then completes. */
static _Atomic int gt_a4_done;
static int gt_a4_phase[4], gt_a4_color[4], gt_a4_ok[4];

static void *gt_a4_mutator(void *arg)
{
    int id = (int)(intptr_t)arg;
    hk_tid = id;
    proc_id = id;
    kl_enter_safepoint();
    while (!(atomic_load_explicit(&gc.nstopped, memory_order_relaxed) & GC_GATE_CLOSED))
        sched_yield();
    kl_leave_safepoint(); /* waits at the closed gate of STW-1 */
    gt_a4_phase[id] = gt_relaxed_phase();
    Processor *p = &procs[proc_id];
    size_t nb0 = gc_nb_count(p->nb);
    uint32_t wb0 = p->wb->count;
    Node *a = new_node(sizeof(Node));
    Node *b = new_node(sizeof(Node));
    gc_wb_store_ptr((void **)&a->left, b);
    gt_a4_color[id] = color_of(a);
    gt_a4_ok[id] = gc_nb_count(p->nb) - nb0 == 2 && p->wb->count - wb0 == 1 &&
                   a->left == (Object *)b;
    if (atomic_fetch_add(&gt_a4_done, 1) == 2)
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

static void cms_multi_resume(void)
{
    nmutators = 4;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    atomic_store_explicit(&hk_multi_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    size_t v0 = gc.stats.cms_cycles;
    size_t bf = gc.stats.buffer_fallbacks, pf = gc.stats.pressure_fallbacks;
    pthread_t t[4];
    for (int i = 1; i <= 3; i++) {
        if (pthread_create(&t[i], NULL, gt_a4_mutator, (void *)(intptr_t)i)) _exit(180);
    }
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    for (int i = 1; i <= 3; i++) pthread_join(t[i], NULL);
    for (int i = 1; i <= 3; i++) {
        if (hk_get(&hk_leave_waits[i]) < 1) _exit(181);     /* held at the gate */
        if (gt_a4_phase[i] != GC_CO_MARK) _exit(182);       /* resumed in CO_MARK */
        if (gt_a4_color[i] != GC_COLOR_BLACK) _exit(183);   /* black allocation */
        if (!gt_a4_ok[i]) _exit(184);                       /* registered, barrier on */
    }
    if (gc.stats.cms_cycles != v0 + 1) _exit(185);
    if (gc.stats.buffer_fallbacks != bf || gc.stats.pressure_fallbacks != pf) _exit(186);
    if (mine < 1 || atomic_load(&gc.force_full)) _exit(187);
    if (gc_phase() != GC_DONE || gt_word() != 0) _exit(188);
}

/* 10C B8: WB exhaustion while the GC thread is consuming a filled buffer.
 * P1 fills buffer A (submitted normally). The GC thread takes A, marks it
 * and is held by the consumed hook BEFORE returning A to the free pool. In
 * that window P1 fills its current buffer B with malloc failing: the free
 * pool is empty (A is still the GC's), so force_full is set and B stays
 * with P1. Ownership stays unique: A consumed once and recycled, B never
 * submitted, nothing dangles. */
static WBBuffer *gt_b8_a, *gt_b8_b;
static Node *gt_b8_root; /* permanent root holding the reachable targets */
static Node *gt_b8_t8;   /* independent white target of the dropped record */

static void *gt_b8_worker(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    Node *h = gt_b8_root; /* permanent root: the fallback re-mark finds it */
    gt_b8_a = p->wb;
    int i = 0;
    /* bounded, P-local: p->wb switches when A is submitted */
    for (; i < GC_WB_CAP + 1 && p->wb == gt_b8_a; i++) {
        gc_wb_store_ptr((void **)&h->left, hk_targets[i % HK_TARGETS]);
    }
    /* GC_WB_CAP + 1 stores: the last one (index 256 % 8 == 0) went to B */
    gt_b8_b = p->wb;
    int fill_ok = i == GC_WB_CAP + 1 && gt_b8_b != gt_b8_a && gt_b8_b->count == 1 &&
                  h->left == (Object *)hk_targets[0];
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    /* no poll: wait until the GC thread holds A inside the consumed hook */
    while (!atomic_load_explicit(&hk_consumed, memory_order_acquire)) sched_yield();
    int pool_empty = wbq_free_head() == NULL;
    atomic_store_explicit(&gc_wb_test_fail_alloc, 1, memory_order_relaxed);
    while (p->wb->count < GC_WB_CAP) gc_wb_store_ptr((void **)&h->right, hk_targets[0]);
    void *last = gt_b8_b->entries[GC_WB_CAP - 1];
    /* overflow with an independent white target: its record is dropped */
    gc_wb_store_ptr((void **)&h->right, gt_b8_t8);
    atomic_store_explicit(&gc_wb_test_fail_alloc, 0, memory_order_relaxed);
    gt_cms_exhaust_ok = fill_ok && pool_empty && gt_b8_a != gt_b8_b &&
                        atomic_load(&gc.force_full) && p->wb == gt_b8_b &&
                        gt_b8_b->count == GC_WB_CAP && !wbq_filled_head() &&
                        gt_b8_b->entries[GC_WB_CAP - 1] == last &&
                        last == hk_targets[0] && h->right == (Object *)gt_b8_t8 &&
                        color_of(gt_b8_t8) == GC_COLOR_WHITE;
    atomic_store_explicit(&hk_consumed_ack, 1, memory_order_release);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

static void cms_consume_exhaust(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    GCHooks hooks = { .on_free = on_free };
    gc_set_hooks(&hooks);
    watch_reset();
    gt_b8_root = new_perm_node(1);
    for (int i = 0; i < HK_TARGETS; i++) hk_targets[i] = watch(new_node(sizeof(Node)));
    gt_b8_t8 = watch(new_node(sizeof(Node)));
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_consumed_on, 1, memory_order_relaxed);
    size_t v0 = gc.stats.cms_cycles;
    size_t bf = gc.stats.buffer_fallbacks, pf = gc.stats.pressure_fallbacks;
    pthread_t t;
    if (pthread_create(&t, NULL, gt_b8_worker, NULL)) _exit(160);
    gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t, NULL);
    gc_set_hooks(NULL);
    if (!gt_cms_exhaust_ok) _exit(161);
    if (hk_get(&hk_consumed_gray) != HK_TARGETS) _exit(162); /* A grayed them */
    if (hk_get(&hk_consumed_calls) != 1) _exit(170);        /* A consumed once */
    if (gc.wbq.free_list != gt_b8_a || gt_b8_a->next) _exit(163); /* A recycled */
    if (procs[1].wb != gt_b8_b || gt_b8_b->count != 0) _exit(164); /* B kept, reset */
    if (gc.stats.cms_cycles != v0 + 1) _exit(165);
    if (gc.stats.buffer_fallbacks != bf + 1 || gc.stats.pressure_fallbacks != pf) _exit(166);
    if (atomic_load(&gc.force_full) || gc.wbq.filled_head) _exit(167);
    if (gc_phase() != GC_DONE || gt_word() != 0) _exit(168);
    /* full re-mark from the roots: reachable survive (t8 despite its dropped
     * record), the grayed-but-unreachable 1..7 are freed (colors reset) */
    if (was_freed(hk_targets[0]) != 0 || was_freed(gt_b8_t8) != 0) _exit(169);
    for (int i = 1; i < HK_TARGETS; i++) {
        if (was_freed(hk_targets[i]) != 1) _exit(171);
    }
    if (nr_watched_freed() != HK_TARGETS - 1) _exit(172);
}

/* 10C B6 + B7: two P really set force_full concurrently. P1 takes the WB
 * exhaustion branch, P2 the NB chunk-failure branch; the test hook right
 * before each real store holds both until the other arrives, so neither
 * can skip its store through the early force_full check. Exactly one
 * fallback follows. B7: after the flag both keep writing / allocating
 * black. New-black registration is skipped and a FULL WBBuffer gets no
 * record, but a not-yet-full WBBuffer still appends (conservative
 * over-recording, gcwb.c fast path); nothing waits, the values land. Both
 * object graphs hang off permanent roots, so the full re-mark must keep
 * them: x and y were allocated after their registration was dropped. */
static Node *gt_ff_root[3];
static void *gt_ff_obj[3][2];
static Node *gt_ff_h; /* P2's new-black parent, hung off gt_ff_root[2] */
static pthread_mutex_t gt_watch_lock = PTHREAD_MUTEX_INITIALIZER;

static void *watch_mt(void *p)
{
    pthread_mutex_lock(&gt_watch_lock);
    watch(p);
    pthread_mutex_unlock(&gt_watch_lock);
    return p;
}

static _Atomic int gt_ff_ready;
static _Atomic int gt_ff_arrive;
static _Atomic int gt_ff_done;
static int gt_ff_ok[3];

static void gt_ff_hook(void)
{
    atomic_fetch_add(&gt_ff_arrive, 1);
    while (atomic_load(&gt_ff_arrive) < 2) sched_yield(); /* no poll */
}

static void gt_ff_finish(int id, int ok)
{
    gt_ff_ok[id] = ok;
    if (atomic_fetch_add(&gt_ff_done, 1) == 1)
        atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
}

static void *gt_ff_wb(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    Node *h = gt_ff_root[1]; /* permanent root */
    Node *v1 = watch_mt(new_node(sizeof(Node)));
    Node *v2 = watch_mt(new_node(sizeof(Node)));
    gt_ff_obj[1][0] = v1;
    gt_ff_obj[1][1] = v2;
    atomic_fetch_add(&gt_ff_ready, 1);
    while (atomic_load(&gt_ff_ready) < 2) sched_yield();
    atomic_store_explicit(&gc_wb_test_fail_alloc, 1, memory_order_relaxed);
    while (p->wb->count < GC_WB_CAP) gc_wb_store_ptr((void **)&h->left, v1);
    WBBuffer *full = p->wb;
    gc_wb_store_ptr((void **)&h->left, v2); /* hook, then the real store */
    /* B7: the buffer is FULL and the flag set: no record, no overwrite */
    for (int i = 0; i < 64; i++) gc_wb_store_ptr((void **)&h->right, v1);
    gt_ff_finish(1, p->wb == full && full->count == GC_WB_CAP &&
                        full->entries[GC_WB_CAP - 1] == (void *)v1 &&
                        h->left == (Object *)v2 && h->right == (Object *)v1);
    return NULL;
}

static void *gt_ff_nb(void *arg)
{
    (void)arg;
    hk_tid = 3;
    proc_id = 2;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    /* three-level graph: permanent root -> new-black h -> x -> y. h is
     * allocated in CO_MARK (registers, creates the first NB chunk) and hung
     * off the root through the real barrier */
    Node *h = watch_mt(new_node(sizeof(Node)));
    gt_ff_h = h;
    gc_wb_store_ptr((void **)&gt_ff_root[2]->left, h);
    /* bounded fill of the tail chunk; never rely on an implicit first chunk */
    for (int k = 0; k < GC_NB_CAP; k++) {
        if (p->nb->tail && p->nb->tail->count == GC_NB_CAP) break;
        new_node(sizeof(Node));
    }
    int filled = p->nb->tail && p->nb->tail->count == GC_NB_CAP;
    size_t n0 = gc_nb_count(p->nb);
    atomic_fetch_add(&gt_ff_ready, 1);
    while (atomic_load(&gt_ff_ready) < 2) sched_yield();
    atomic_store_explicit(&gc_nb_test_fail_alloc, 1, memory_order_relaxed);
    Node *x = watch_mt(new_node(sizeof(Node))); /* hook, then the real store */
    atomic_store_explicit(&gc_nb_test_fail_alloc, 0, memory_order_relaxed);
    Node *y = watch_mt(new_node(sizeof(Node))); /* B7: flag set, chunk malloc ok */
    gt_ff_obj[2][0] = x;
    gt_ff_obj[2][1] = y;
    /* B7: this P's WBBuffer is NOT full, so it still appends after the flag */
    uint32_t wb0 = p->wb->count;
    gc_wb_store_ptr((void **)&h->left, x);
    gc_wb_store_ptr((void **)&x->left, y);
    gt_ff_finish(2, filled && gc_nb_count(p->nb) == n0 && color_of(x) == GC_COLOR_BLACK &&
                        color_of(y) == GC_COLOR_BLACK && h->left == (Object *)x &&
                        x->left == (Object *)y && wb0 < GC_WB_CAP - 2 &&
                        p->wb->count == wb0 + 2);
    return NULL;
}

static void cms_multi_force_full(void)
{
    nmutators = 3;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    gc_wb_test_fail_hook = gt_ff_hook;
    gc_nb_test_fail_hook = gt_ff_hook;
    GCHooks hooks = { .on_free = on_free };
    gc_set_hooks(&hooks);
    watch_reset();
    gt_ff_root[1] = new_perm_node(1); /* before the cycle, in GC_DONE */
    gt_ff_root[2] = new_perm_node(1);
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    size_t v0 = gc.stats.cms_cycles;
    size_t bf = gc.stats.buffer_fallbacks, pf = gc.stats.pressure_fallbacks;
    pthread_t t1, t2;
    if (pthread_create(&t1, NULL, gt_ff_wb, NULL)) _exit(150);
    if (pthread_create(&t2, NULL, gt_ff_nb, NULL)) _exit(150);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);
    gc_set_hooks(NULL);
    atomic_store_explicit(&gc_wb_test_fail_alloc, 0, memory_order_relaxed);
    /* B7: the full re-mark keeps every rooted object, including x / y whose
     * new-black registration was dropped or skipped */
    for (int i = 1; i <= 2; i++) {
        for (int j = 0; j < 2; j++) {
            if (was_freed(gt_ff_obj[i][j]) != 0) _exit(158);
        }
    }
    if (nr_watched_freed() != 0) _exit(159);
    /* both failure branches reached the store point (the store follows the hook) */
    if (atomic_load(&gt_ff_arrive) != 2) _exit(151);
    if (!gt_ff_ok[1]) _exit(152);
    if (!gt_ff_ok[2]) _exit(153);
    if (gc.stats.cms_cycles != v0 + 1) _exit(154);
    if (gc.stats.buffer_fallbacks != bf + 1 || gc.stats.pressure_fallbacks != pf) _exit(155);
    if (mine < 1 || atomic_load(&gc.force_full)) _exit(156);
    if (gc_phase() != GC_DONE || gt_word() != 0 || gc.wbq.filled_head) _exit(157);
    if (was_freed(gt_ff_h) != 0) _exit(161);
    if (gt_ff_root[1]->left != gt_ff_obj[1][1] || gt_ff_root[2]->left != (Object *)gt_ff_h ||
        gt_ff_h->left != gt_ff_obj[2][0])
        _exit(160);
    /* the rest of both graphs after the re-mark: root1.right -> v1, x -> y */
    if (gt_ff_root[1]->right != gt_ff_obj[1][0]) _exit(162);
    if (((Node *)gt_ff_obj[2][0])->left != gt_ff_obj[2][1]) _exit(163);
}

/* 10C B5: the last write before STW-2 stops the mutator triggers force_full.
 * The GC thread has requested STW-2 and is parked before waiting; P1 is
 * still running (it must not poll here: it would stop and deadlock on the
 * hook), exhausts its WBBuffer with the replacement malloc failing, then
 * lets the GC go. The final check after the world stopped must see the flag
 * and take the full fallback. */
static void *gt_stw2_writer(void *arg)
{
    (void)arg;
    hk_tid = 2;
    proc_id = 1;
    while (!hk_get(&hk_comark_reached)) kl_safepoint_poll();
    Processor *p = &procs[proc_id];
    Node *h = new_node(sizeof(Node));
    Node *v1 = new_node(sizeof(Node));
    Node *v2 = new_node(sizeof(Node));
    atomic_store_explicit(&hk_comark_go, 1, memory_order_relaxed);
    while (!hk_get(&hk_stw2_reached)) sched_yield(); /* no poll */
    int before = atomic_load(&gc.force_full);
    gt_phase_seen = gt_relaxed_phase();
    atomic_store_explicit(&gc_wb_test_fail_alloc, 1, memory_order_relaxed);
    while (p->wb->count < GC_WB_CAP) gc_wb_store_ptr((void **)&h->left, v1);
    WBBuffer *full = p->wb;
    /* overflow with a distinct value: the store must land, the record not */
    gc_wb_store_ptr((void **)&h->left, v2);
    atomic_store_explicit(&gc_wb_test_fail_alloc, 0, memory_order_relaxed);
    gt_cms_exhaust_ok = !before && atomic_load(&gc.force_full) && p->wb == full &&
                        full->count == GC_WB_CAP &&
                        full->entries[GC_WB_CAP - 1] == (void *)v1 &&
                        h->left == (Object *)v2;
    atomic_store_explicit(&hk_stw2_go, 1, memory_order_relaxed);
    while (!atomic_load_explicit(&gt_cms_stop, memory_order_relaxed)) kl_safepoint_poll();
    return NULL;
}

static void cms_stw2_last_write(void)
{
    nmutators = 2;
    child_ready();
    gc.mode = GC_MODE_CMS;
    proc_id = 0;
    atomic_store_explicit(&hk_comark_on, 1, memory_order_relaxed);
    atomic_store_explicit(&hk_stw2_on, 1, memory_order_relaxed);
    size_t v0 = gc.stats.cms_cycles;
    size_t bf = gc.stats.buffer_fallbacks, pf = gc.stats.pressure_fallbacks;
    pthread_t t;
    if (pthread_create(&t, NULL, gt_stw2_writer, NULL)) _exit(140);
    gc_alloc_bytes(LARGE);
    size_t mine = gc_collect();
    atomic_store_explicit(&gt_cms_stop, 1, memory_order_relaxed);
    pthread_join(t, NULL);
    if (!gt_cms_exhaust_ok) _exit(141);
    if (gt_phase_seen != GC_CO_MARK) _exit(142); /* barrier still on */
    if (gc.stats.cms_cycles != v0 + 1) _exit(143);
    if (gc.stats.buffer_fallbacks != bf + 1 || gc.stats.pressure_fallbacks != pf) _exit(144);
    if (mine < 1 || atomic_load(&gc.force_full)) _exit(145);
    if (gc_phase() != GC_DONE || gt_word() != 0 || gc.wbq.filled_head) _exit(146);
}

/* 10A.2-A protocol boundaries: a broken enter/leave pairing must abort,
 * never let the GC close on an incomplete stop set */
static void die_stop_over_participants(void)
{
    child_ready();
    gc_stop(); /* no GC thread: this child is the GC side */
    kl_enter_safepoint();
    kl_enter_safepoint(); /* one P counted twice, 2 > 1 participant */
    expect_abort();
    gc_wait_stopped(1);
}

static void die_leave_without_enter(void)
{
    child_ready();
    gc_stop();
    expect_abort();
    kl_leave_safepoint();
}

/* A refused stop must leave the gate word exactly as it was: the abort
 * handler compares it, so a check placed after the RMW would fail here. */
static uint32_t gate_expect;

static void on_gate_abort(int sig)
{
    (void)sig;
    if (atomic_load(&gc.nstopped) != gate_expect) _exit(87);
    _exit(CHILD_ABORTED);
}

static void expect_gate_abort(uint32_t word)
{
    gate_expect = word;
    if (signal(SIGABRT, on_gate_abort) == SIG_ERR) _exit(3);
}

static void die_enter_while_closed(void)
{
    child_ready();
    gc_stop();
    kl_enter_safepoint();
    gc_wait_stopped(1); /* closed */
    expect_gate_abort(GC_GATE_CLOSED | 1);
    kl_enter_safepoint();
}

static void die_stop_count_overflow(void)
{
    child_ready();
    gc_stop();
    atomic_store(&gc.nstopped, GC_GATE_COUNT); /* at capacity, gate open */
    expect_gate_abort(GC_GATE_COUNT);
    kl_enter_safepoint();
}

static void die_leave_unchanged(void)
{
    child_ready();
    gc_stop();
    expect_gate_abort(0);
    kl_leave_safepoint();
}

/* lock-free + futex word layout the signal path relies on */
static int gate_platform_ok(void)
{
    return atomic_is_lock_free(&gc.nstopped) && atomic_is_lock_free(&gc.active) &&
           atomic_is_lock_free(&gc.state) && sizeof(gc.nstopped) == 4 &&
           ((uintptr_t)&gc.nstopped % 4) == 0 && ((uintptr_t)&gc.active % 4) == 0;
}

static void die_no_p_alloc(void)
{
    child_ready();
    no_p = 1;
    expect_abort();
    (void)gc_alloc(LARGE);
}

static void die_no_p_perm(void)
{
    child_ready();
    no_p = 1;
    expect_abort();
    (void)gc_alloc_perm(sizeof(Node), 1);
}

static void die_no_p_collect(void)
{
    child_ready();
    no_p = 1;
    expect_abort();
    gc_collect();
}

static void die_collect_before_ready(void)
{
    child_init();
    expect_abort();
    gc_collect();
}

static void die_collect_after_stop(void)
{
    child_ready();
    gc_stop();
    expect_abort();
    gc_collect();
}

/* teardown window: after gc_stop a thread without a P may allocate again */
static void live_no_p_after_stop(void)
{
    child_ready();
    gc_stop();
    no_p = 1;
    (void)gc_alloc(LARGE);
    (void)gc_alloc_perm(sizeof(Node), 1);
}

static void die_stw_alloc(void)
{
    child_ready();
    atomic_store_explicit(&gc.state, GC_FULL, memory_order_release);
    expect_abort();
    (void)gc_alloc(sizeof(Node));
}

static void test_illegal(void)
{
    test_cond("pressure: unsatisfiable allocation aborts without retry", dies(die_pressure));
    test_cond("pressure: trigger, settled small, projected large classified at registration",
              lives(allocation_requests));
    test_cond("pressure: projected usage does not wrap at SIZE_MAX",
              gc_exceeds(SIZE_MAX - 1, 2, SIZE_MAX) && !gc_exceeds(SIZE_MAX - 1, 1, SIZE_MAX));
    test_cond("tickets: cutoff, delayed consumption, reuse and pressure fallback",
              lives(ticket_sequence));
    test_cond("quiesce: closes requests, idempotent, no later collection",
              lives(quiesce_closes_requests));
    test_cond("quiesce: gc_collect afterwards aborts", dies(die_collect_after_quiesce));
    test_cond("quiesce: refused inside a CMS cycle", dies(die_quiesce_in_cycle));
    test_cond("quiesce: refused with an unconsumed request slot", dies(die_quiesce_unconsumed));
    test_cond("quiesce: refused with a pending request (no drain)", dies(die_quiesce_pending));
    test_cond("quiesce: request past the fast check refused under gc.lock",
              dies(die_request_after_close));
    test_cond("quiesce: real race, request paused past the check is refused",
              dies(die_request_races_quiesce));
    test_cond("quiesce: gc_ready after quiesce refused", dies(die_ready_after_quiesce));
    test_cond("quiesce: repeated gc_ready before quiesce compatible", lives(live_ready_twice));
    test_cond("gate: leave blocks while closed, sees the GC's plain writes",
              lives(gate_blocks_leave));
    test_cond("gate: no close after a mutator left, until it stops again",
              lives(gate_left_before_close));
    test_cond("gate: 2000 cross-thread rounds, each leave sees its round", lives(gate_many_cycles));
    test_cond("gate: one stop spans 50 cycles, leave sees the last write",
              lives(gate_one_stop_many_cycles));
    test_cond("gate: three P leave at once, none passes a closed gate", lives(gate_multi_leave));
    test_cond("gate: spurious futex wakes never open the gate", lives(gate_spurious_wake));
    test_cond("gate: real SIGSEGV path parks, resumes, sees GC writes", lives(gate_fault_path));
    test_cond("gate: ticket waiter resumes across a later cycle, no deadlock",
              lives(ticket_resume_across_cycle));
    test_cond("cms: real cycle overlaps a running mutator, VERIFY passes",
              lives(cms_real_overlap));
    test_cond("cms: GC consumes a filled buffer while the mutator runs",
              lives(cms_concurrent_consume));
    test_cond("cms: buffer exhaustion during overlap takes the full fallback",
              lives(cms_buffer_fallback));
    test_cond("cms: pressure request during overlap merges and falls back",
              lives(cms_pressure_fallback));
    test_cond("cms: new-black chunk failure during overlap takes the full fallback",
              lives(cms_nb_fallback));
    test_cond("cms F4: normal / WB / pressure / NB fallbacks alternate, no drift",
              lives(cms_fallback_alternate));
    test_cond("cms F5: pressure request after N's cutoff runs N+1 fallback, N+2 clean",
              lives(cms_fallback_pressure_interleave));
    test_cond("cms B4: tiny heap after a real CMS cycle ends in OOM panic",
              dies_with(die_cms_tiny_heap_oom, gt_oom_msg));
    test_cond("cms: last write before STW-2 stops sets force_full, final check falls back",
              lives(cms_stw2_last_write));
    test_cond("cms: two P set force_full concurrently, one fallback, writes go on",
              lives(cms_multi_force_full));
    test_cond("cms: WB exhaustion while the GC consumes a filled buffer, ownership unique",
              lives(cms_consume_exhaust));
    test_cond("cms: three P resume at once from a real STW-1 into CO_MARK",
              lives(cms_multi_resume));
    test_cond("cms: ticket waiter keeps its result across a later CMS cycle",
              lives(cms_ticket_across_cycle));
    test_cond("cms C2: unconsumed cycle-1 result survives cycle 2",
              lives(cms_unconsumed_two_cycles));
    test_cond("cms C3: two unconsumed results survive cycle 3, reverse consume",
              lives(cms_unconsumed_three_cycles));
    test_cond("cms C4: three P request in one CO_MARK, one batch, same freed",
              lives(cms_multi_request_same_batch));
    test_cond("cms C5: request after the STW-2 cutoff belongs to the next cycle",
              lives(cms_ticket_cutoff_boundary));
    test_cond("cms C6: 2 P all waiting on tickets, GC finishes alone",
              lives(cms_all_waiting_2));
    test_cond("cms C6: 4 P all waiting on tickets, GC finishes alone",
              lives(cms_all_waiting_4));
    test_cond("cms C6: 8 P all waiting on tickets, GC finishes alone",
              lives(cms_all_waiting_8));
    test_cond("cms D1: worker exits in CO_MARK, stop count balanced",
              lives(cms_worker_exit_comark));
    test_cond("cms D1: worker exits in the STW-2 request window",
              lives(cms_worker_exit_stw2));
    test_cond("cms D1: 3 of 4 P exit in one cycle", lives(cms_multi_worker_exit_4));
    test_cond("cms D1: 7 of 8 P exit in one cycle", lives(cms_multi_worker_exit_8));
    test_cond("cms D1: exited worker counted across two later cycles",
              lives(cms_exited_worker_across_cycles));
    test_cond("cms D2: request past the fast check refused after a CMS cycle",
              dies_with(die_cms_request_races_quiesce, gt_d2_msg));
    test_cond("cms D2: quiesce after CMS cycles, idempotent, door closed",
              lives(cms_quiesce_after_cycles));
    test_cond("cms D2: gc_collect after CMS quiesce aborts",
              dies(die_cms_collect_after_quiesce));
    test_cond("cms D2: gc_ready after CMS quiesce aborts",
              dies(die_cms_ready_after_quiesce));
    test_cond("gate: more stopped than participants aborts", dies(die_stop_over_participants));
    test_cond("gate: leave without enter aborts", dies(die_leave_without_enter));
    test_cond("gate: enter while closed aborts, word unchanged", dies(die_enter_while_closed));
    test_cond("gate: stop count overflow aborts, word unchanged", dies(die_stop_count_overflow));
    test_cond("gate: leave without enter aborts, word unchanged", dies(die_leave_unchanged));
    test_cond("gate: atomics lock-free, futex words 4-byte aligned", gate_platform_ok());
    test_cond("die: no-P object alloc after gc_ready", dies(die_no_p_alloc));
    test_cond("die: no-P perm/root alloc after gc_ready", dies(die_no_p_perm));
    test_cond("die: no-P gc_collect", dies(die_no_p_collect));
    test_cond("die: gc_collect before gc_ready", dies(die_collect_before_ready));
    test_cond("die: gc_collect after gc_stop", dies(die_collect_after_stop));
    test_cond("live: no-P alloc after gc_stop", lives(live_no_p_after_stop));
#ifndef NDEBUG
    test_cond("die: allocation in an STW phase (debug assert)", dies(die_stw_alloc));
#else
    (void)die_stw_alloc;
#endif
}

int main(void)
{
    /* death tests first: the parent has no GC thread yet */
    test_illegal();

    gc_init();
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    test_startup_window();
    gc_ready();

    test_done_white();
    test_comark_black();
    test_comark_perm();
    test_multi_p();
    test_chunk_boundary();
    test_force_full();

    /* 9.4: one permanent root set + free tracking for the Remark tests */
    rs = gc_alloc_perm(sizeof(RootSet), 1);
    INIT_OBJECT_HEAD(rs, &rootset_type, 0);
    GCHooks hooks = { .on_free = on_free, .on_collect = on_collect };
    gc_set_hooks(&hooks);
    test_nb_object_values();
    test_nb_chain_fixpoint();
    test_nb_multi_p_chunks();
    test_nb_bytes_floating();
    test_nb_force_full();
    test_cycle_normal();
    test_cycle_force_full_early();
    test_cycle_force_full_late();
    test_cycle_sequence();
    test_span_transitions();
    test_multi_cycle();
    test_watch_address_reuse();
    gc_set_hooks(NULL);

    test_slow_path_collect();

    gc_fini();
    test_report();
    return 0;
}
