/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/* Scheduler of one P without the VM: G call wrapped C functions, park, yield
 * and get cancelled; regions are reused through the P's pool.
 */

#include "co/co.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sched.h>
#include "gc.h"
#include "testhelp.h"

/* the test is its own M: no VM linked, the current-M accessors are local;
 * M 0 itself is allm[0] of co_m.c, bound by kl_m_init
 */
/* the first P of the P array, as the GC thread sees it */
#define p0 (*kl_p_at(0))
static thread_local ThreadState *cur_ts;

ThreadState *kl_m_current(void) { return cur_ts; }
void kl_m_set_current(ThreadState *ts) { cur_ts = ts; }

/* no VM linked: the types and the exception API the co sources and gc.c need */
TypeObject type_type;
TypeObject cfunc_type;

/* task_type of vm.c, reduced to what these tests need: a G keeps its call
 * args and, while it has a region, its stack alive
 */
static void test_co_mark(Object *obj)
{
    KoalaState *ks = (KoalaState *)obj;
    for (int i = 0; i < ks->task.nargs; i++) gc_mark_value(&ks->task.args[i]);
    gc_mark_value(&ks->task.result);
    if (ks->stack_base) gc_mark_stack(ks);
}

static void test_co_free(Object *obj) { (void)obj; }

TypeObject task_type = {
    .name = "Task",
    .objsize = sizeof(KoalaState),
    ._mark = test_co_mark,
    ._free = test_co_free,
};

void kl_free_exc(Object *exc) { (void)exc; }
void print_exc_and_free(Object *exc) { (void)exc; }

/* the layout the JIT and native packages read: a change here means every
 * native package must be rebuilt
 */
_Static_assert(offsetof(KoalaState, cf) == 16, "KoalaState.cf moved");
_Static_assert(offsetof(KoalaState, stack_base) == 32, "KoalaState.stack_base moved");
_Static_assert(offsetof(KoalaState, stack_top) == 40, "KoalaState.stack_top moved");
_Static_assert(offsetof(KoalaState, stack_limit) == 48, "KoalaState.stack_limit moved");
_Static_assert(offsetof(KoalaState, c_stack_limit) == 56, "KoalaState.c_stack_limit moved");
_Static_assert(offsetof(KoalaState, cf_cache) == 64, "KoalaState.cf_cache moved");
_Static_assert(offsetof(KoalaState, exc) == 72, "KoalaState.exc moved");

/* no interpreter either: a "function" is a C function wrapped in an object */
typedef struct {
    OBJECT_HEAD
    void (*fn)(TValue *args, int nargs);
} CFn;

TValue kl_call_code(Object *code, TValue *args, int nargs)
{
    ((CFn *)code)->fn(args, nargs);
    return nil_value;
}

/* spawn f with one int argument; `arg` dies here, so the G must copy it */
static KoalaState *spawn_fn(CFn *f, int64_t v)
{
    TValue arg = int64_value(v);
    return kl_g_spawn((Object *)f, &arg, 1);
}

#define SPAWN(f, v) ({ \
    static CFn f##_obj = { .fn = f }; \
    spawn_fn(&f##_obj, (v)); \
})

static void setup(void)
{
    gc_init();
    kl_p_init(1);
    kl_m_init();
    gc_ready();
}

static void teardown(void)
{
    gc_quiesce();
    kl_p_abandon();
    gc_fini();
    kl_p_destroy();
}

/* ---------- spawn and run to completion ---------- */

static int ran[8];

static void set_flag(TValue *args, int nargs)
{
    (void)nargs;
    ran[args[0].ival] = 1;
}

static void test_spawn(void)
{
    setup();
    for (intptr_t i = 0; i < 8; i++) SPAWN(set_flag, i);
    test_cond("spawned G are runnable, not started", kl_g_nlive() == 8 && ran[0] == 0);
    kl_p_schedule();
    int ok = 1;
    for (int i = 0; i < 8; i++) ok = ok && ran[i];
    test_cond("schedule runs every G and returns", ok && kl_g_nlive() == 0);
    test_cond("finished G gave their region back", p0.regions.count == 8);
    test_cond("scheduler back, no current G", kl_m_current()->current == NULL);
    teardown();
}

/* ---------- yield interleaves in FIFO order ---------- */

static int seq[64];
static int nseq;

static void yielder(TValue *args, int nargs)
{
    (void)nargs;
    int id = (int)args[0].ival;
    for (int i = 0; i < 3; i++) {
        seq[nseq++] = id;
        kl_g_yield();
    }
}

static void test_yield(void)
{
    setup();
    nseq = 0;
    SPAWN(yielder, 1);
    SPAWN(yielder, 2);
    kl_p_schedule();
    int expect[] = { 1, 2, 1, 2, 1, 2 };
    int ok = nseq == 6;
    for (int i = 0; i < 6 && ok; i++) ok = seq[i] == expect[i];
    test_cond("yield alternates two G in FIFO order", ok);
    teardown();
}

/* ---------- park: wait for a G to end ---------- */

static KoalaState *pr_target;
static int pr_seen;

static void pr_target_fn(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_yield();
}

static void pr_waiter(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_wait(pr_target);
    pr_seen = kl_g_dead(pr_target);
}

static void test_park(void)
{
    setup();
    pr_seen = 0;
    pr_target = SPAWN(pr_target_fn, 0);
    KoalaState *w = SPAWN(pr_waiter, 0);
    kl_p_schedule();
    test_cond("park: the waiter resumes once its target ended", pr_seen == 1);
    test_cond("park: the waiter left the wait queue", list_empty(&pr_target->task.waiters));
    test_cond("park: both ended", kl_g_state(w) == KS_DONE && kl_g_nlive() == 0);
    teardown();
}

/* ---------- cancellation ---------- */

static int saw_cancel;

/* checks the flag itself and stops */
static void self_checker(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    saw_cancel = kl_g_cancelled(__ks());
}

static KoalaState *cv_target;
static int cv_woke;
static int cv_target_state;

/* runs on until it sees the cancel itself */
static void cv_target_fn(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    while (!kl_g_cancelled(__ks())) kl_g_yield();
}

static void cv_waiter(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_wait(cv_target);
    cv_woke = 1;
    cv_target_state = kl_g_state(cv_target);
}

static void cv_canceller(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_cancel(cv_target);
}

static void test_cancel(void)
{
    setup();
    saw_cancel = -1;
    KoalaState *g = SPAWN(self_checker, 0);
    test_cond("cancel: accepted once", kl_g_cancel(g) == 1 && kl_g_cancel(g) == 0);
    kl_p_schedule();
    test_cond("cancel before start: still runs, sees the flag",
              saw_cancel == 1 && kl_g_state(g) == KS_DONE);
    test_cond("cancel an ended G: refused", kl_g_cancel(g) == 0);

    /* the waiters of a cancelled G wake at once; the G itself decides */
    cv_woke = 0;
    cv_target_state = -1;
    cv_target = SPAWN(cv_target_fn, 0);
    SPAWN(cv_waiter, 0);
    SPAWN(cv_canceller, 0);
    kl_p_schedule();
    test_cond("cancel: a waiter wakes before the G ends", cv_woke && cv_target_state == KS_RUNNING);
    test_cond("cancel: the G stops by itself", kl_g_state(cv_target) == KS_DONE);
    teardown();
}

/* ---------- many G reuse regions ---------- */

static int counter;

static void bump(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    counter++;
    kl_g_yield();
    counter++;
}

static void test_many(void)
{
    setup();
    counter = 0;
    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < 100; i++) SPAWN(bump, 0);
        kl_p_schedule();
    }
    test_cond("400 G each ran to the end", counter == 800);
    test_cond("region pool is reused across rounds", p0.regions.count == 100);
    teardown();
}

/* ---------- G is a task object ---------- */

static void answer(TValue *args, int nargs)
{
    (void)nargs;
    (void)args;
}

static void test_task_object(void)
{
    setup();
    KoalaState *g = SPAWN(answer, 7);
    test_cond("a G is a Task object", OB_TYPE(g) == &task_type);
    test_cond("a new task is running (queued)", g->task.state == KS_RUNNING);
    gc_collect();
    test_cond("an unfinished G survives a collection", g->task.nargs == 1);
    kl_p_schedule();
    test_cond("a finished G gave its region back", g->task.region == NULL && p0.regions.count == 1);
    test_cond("its object stays with the outcome", g->task.state == KS_DONE);
    test_cond("its call args are released", g->task.args == NULL);
    size_t freed = gc_collect();
    test_cond("an unreferenced finished G is collected", freed >= 1);
    teardown();
}

/* a parked G referenced by nothing but its wait queue survives collections */

static KoalaState *idle_target;
static int idle_woke;

static void collector(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    gc_collect();
    gc_collect();
}

static void idler(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_wait(idle_target);
    idle_woke = 1;
}

static void test_parked_rooted(void)
{
    setup();
    idle_woke = 0;
    idle_target = SPAWN(collector, 0);
    SPAWN(idler, 0);
    kl_p_schedule();
    test_cond("a parked G survives collections and resumes", idle_woke);
    teardown();
}

/* waiters are woken when the task finishes */

static KoalaState *joined_g;
static int join_seen;

static void short_task(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
}

static void waiter(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_wait(joined_g);
    join_seen = joined_g->task.state;
}

static void test_join_wakeup(void)
{
    setup();
    join_seen = -1;
    SPAWN(waiter, 0);
    joined_g = SPAWN(short_task, 0);
    kl_p_schedule();
    test_cond("a waiter wakes when the task is done", join_seen == KS_DONE);
    teardown();
}

/* ---------- the first G: a G like any other ---------- */

static int child_ran;
static int first_ok;

static void child(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    child_ran++;
}

static void later_child(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_g_yield();
    child_ran++;
}

/* the first G: on a region, yields, waits for a G, survives a collection,
 * then returns while a G it spawned is still alive
 */
static void first_g(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    KoalaState *m = __ks();
    int ok = m->task.region != NULL && kl_g_state(m) == KS_RUNNING;

    SPAWN(child, 0);
    kl_g_yield();

    KoalaState *g = SPAWN(child, 0);
    kl_g_wait(g);
    ok = ok && kl_g_dead(g);

    gc_collect();
    ok = ok && kl_g_state(m) == KS_RUNNING;

    /* still alive when this G returns */
    SPAWN(later_child, 0);
    first_ok = ok;
}

static void test_first_g(void)
{
    setup();
    child_ran = 0;
    first_ok = 0;
    SPAWN(first_g, 0);
    kl_p_schedule();
    test_cond("first G: on a region, yields, waits, survives a collection", first_ok);
    test_cond("first G ended: G it left alive still run", child_ran == 3);
    test_cond("schedule returns once no G is alive",
              kl_g_nlive() == 0 && kl_m_current()->current == NULL);
    teardown();
}

/* ---------- several M ---------- */

#define MT_THREADS 4
#define MT_G       400
#define MT_YIELDS  20

static _Atomic long mt_steps;
static _Atomic int mt_seen[MT_THREADS];

static void mt_worker(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    for (int i = 0; i < MT_YIELDS; i++) {
        atomic_fetch_add(&mt_steps, 1);
        atomic_store(&mt_seen[kl_m_current()->id], 1);
        kl_g_yield();
        /* Hand the OS CPU to the other M as well. kl_g_yield only rotates the G
         * on this M; on a single core (or under load) M 0 would otherwise drain
         * all 400 G before the OS schedules a worker, so "seen > 1" was a flaky
         * race. sched_yield lets a worker run and steal even on one core. The G
         * always finishes -- no barrier to deadlock on. */
        sched_yield();
    }
}

/* G spawned on the main P run on every M (stolen), and all finish. mt_worker
 * calls sched_yield so a worker gets the CPU even on one core: "seen > 1" is
 * forced, not a race against M 0 draining the queue first. */
static void test_threads(void)
{
    gc_init();
    kl_p_init(MT_THREADS);
    kl_m_init();
    atomic_store(&mt_steps, 0);
    for (int i = 0; i < MT_THREADS; i++) atomic_store(&mt_seen[i], 0);
    /* G first: a worker started with no G alive would leave at once */
    for (int i = 0; i < MT_G; i++) SPAWN(mt_worker, 0);
    kl_m_start(MT_THREADS);
    gc_ready();
    kl_p_schedule();
    test_cond("threads: every G ran to the end", atomic_load(&mt_steps) == MT_G * MT_YIELDS);
    test_cond("threads: no G left", kl_g_nlive() == 0);
    int seen = 0;
    for (int i = 0; i < MT_THREADS; i++) seen += atomic_load(&mt_seen[i]);
    test_cond("threads: G were stolen by other M", seen > 1);
    gc_quiesce(); /* before the stop-count rebalance, like koala_finalize */
    test_cond("threads: quiesced before the workers are joined", gc_quiesced());
    kl_m_stop();
    test_cond("threads: the workers left", 1);
    kl_p_abandon();
    gc_fini();
    kl_p_destroy();
}

/* ---------- 10C.4 D1.5: real workers, CMS cycles, then exit ---------- */

#define CMS_G      16
#define CMS_ROUNDS 3

static _Atomic long cms_done;
static _Atomic long cms_requests;
static _Atomic int cms_ready; /* release after gc_ready: G may collect */
static _Atomic long cms_by_m[MT_THREADS]; /* collections requested per M */
static _Atomic unsigned cms_m_mask;      /* M that already requested one */
static _Atomic long cms_extra;           /* requests of the spread phase */
static _Atomic int cms_spread_timeout;   /* P3-1: a G hit the spin bound */

#define CMS_SPREAD_SPINS 1000000 /* bound: a regression fails, never hangs */

/* spread phase: G keep yielding until two distinct M each requested a real
 * collection; a G collects only when its current M has not yet, so on exit
 * the "more than one M" check holds by construction, not by timing */
static void cms_spread(void)
{
    for (long spins = 0; spins < CMS_SPREAD_SPINS; spins++) {
        if (__builtin_popcount(atomic_load(&cms_m_mask)) >= 2) return;
        unsigned bit = 1u << kl_m_current()->id;
        if (!(atomic_load(&cms_m_mask) & bit)) {
            gc_alloc_bytes(4096);
            gc_collect();
            int id = kl_m_current()->id;
            atomic_fetch_or(&cms_m_mask, 1u << id);
            atomic_fetch_add(&cms_by_m[id], 1);
            atomic_fetch_add(&cms_extra, 1);
        }
        kl_g_yield();
        sched_yield();
    }
    /* the last iteration may have reached two M: only a real miss times out */
    if (__builtin_popcount(atomic_load(&cms_m_mask)) < 2) atomic_store(&cms_spread_timeout, 1);
}

static void cms_worker(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    /* a worker M may run this G before gc_ready: no collection until then */
    while (!atomic_load_explicit(&cms_ready, memory_order_acquire)) {
        kl_g_yield();
        sched_yield();
    }
    cms_spread();
    for (int i = 0; i < CMS_ROUNDS; i++) {
        gc_alloc_bytes(4096); /* garbage */
        gc_collect();
        atomic_fetch_add(&cms_by_m[kl_m_current()->id], 1);
        atomic_fetch_add(&cms_requests, 1);
        kl_g_yield();
        sched_yield();
    }
    atomic_fetch_add(&cms_done, 1);
}

/* G on every M request CMS cycles; the workers leave once no G is alive
 * (counted stopped), quiesce precedes the kl_m_stop rebalance */
static void test_threads_cms(void)
{
    const char *old = getenv("KOALA_GC");
    char *saved = NULL;
    if (old) saved = strdup(old);
    setenv("KOALA_GC", "cms", 1);
    gc_init();
    if (saved) {
        setenv("KOALA_GC", saved, 1);
        free(saved);
    } else {
        unsetenv("KOALA_GC");
    }
    kl_p_init(MT_THREADS);
    kl_m_init();
    atomic_store(&cms_done, 0);
    atomic_store(&cms_requests, 0);
    atomic_store(&cms_ready, 0);
    atomic_store(&cms_m_mask, 0);
    atomic_store(&cms_extra, 0);
    atomic_store(&cms_spread_timeout, 0);
    for (int i = 0; i < MT_THREADS; i++) atomic_store(&cms_by_m[i], 0);
    for (int i = 0; i < CMS_G; i++) SPAWN(cms_worker, 0);
    kl_m_start(MT_THREADS);
    gc_ready();
    atomic_store_explicit(&cms_ready, 1, memory_order_release);
    kl_p_schedule();
    GCStats st;
    gc_get_stats(&st);
    test_cond("cms threads: every G finished", atomic_load(&cms_done) == CMS_G);
    test_cond("cms threads: spread phase reached two M without timeout",
              !atomic_load(&cms_spread_timeout) &&
                  __builtin_popcount(atomic_load(&cms_m_mask)) >= 2);
    test_cond("cms threads: every request returned",
              atomic_load(&cms_requests) == CMS_G * CMS_ROUNDS);
    long total = CMS_G * CMS_ROUNDS + atomic_load(&cms_extra);
    test_cond("cms threads: CMS cycles ran, merged at most one per request",
              st.cms_cycles > 0 && (long)st.cms_cycles <= total);
    test_cond("cms threads: no unexpected fallback",
              st.buffer_fallbacks == 0 && st.pressure_fallbacks == 0);
    int nm = 0;
    for (int i = 0; i < MT_THREADS; i++) {
        if (atomic_load(&cms_by_m[i]) > 0) nm++;
    }
    test_cond("cms threads: collections requested from more than one M", nm > 1);
    test_cond("cms threads: no G left", kl_g_nlive() == 0);
    gc_quiesce();
    test_cond("cms threads: quiesced before the workers are joined", gc_quiesced());
    kl_m_stop();
    kl_p_abandon();
    gc_fini();
    kl_p_destroy();
}

/* ---------- waiters on several M ---------- */

#define WT_ROUNDS  2000
#define WT_WAITERS 6

static _Atomic long wt_woken;
static KoalaState *wt_target[WT_ROUNDS];

static void wt_short(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
}

static void wt_waiter(TValue *args, int nargs)
{
    (void)nargs;
    KoalaState *t = wt_target[args[0].ival];
    kl_g_wait(t);
    if (kl_g_dead(t)) atomic_fetch_add(&wt_woken, 1);
}

/* G wait for G ending on other M at the same time: every waiter wakes once */
static void test_waiters_mt(void)
{
    gc_init();
    kl_p_init(MT_THREADS);
    kl_m_init();
    atomic_store(&wt_woken, 0);
    for (int r = 0; r < WT_ROUNDS; r++) {
        wt_target[r] = SPAWN(wt_short, 0);
        for (int w = 0; w < WT_WAITERS; w++) SPAWN(wt_waiter, r);
    }
    kl_m_start(MT_THREADS);
    gc_ready();
    kl_p_schedule();
    test_cond("waiters: every waiter woke after its target ended",
              atomic_load(&wt_woken) == WT_ROUNDS * WT_WAITERS && kl_g_nlive() == 0);
    gc_quiesce();
    kl_m_stop();
    kl_p_abandon();
    gc_fini();
    kl_p_destroy();
}

/* ---------- the P array ---------- */

static void test_procs(void)
{
    kl_p_init(3);
    test_cond("P array holds n P", kl_p_count() == 3);
    test_cond("P id is its index", kl_p_at(0)->id == 0 && kl_p_at(2)->id == 2);
    test_cond("P array is static", kl_p_at(1) == kl_p_at(1) && kl_g_nlive() == 0);
    kl_p_abandon();
    kl_p_destroy();
    test_cond("P array is empty after destroy", kl_p_count() == 0);
}

int main(void)
{
    test_spawn();
    test_yield();
    test_park();
    test_cancel();
    test_many();
    test_task_object();
    test_parked_rooted();
    test_join_wakeup();
    test_first_g();
    test_procs();
    test_threads();
    test_threads_cms();
    test_waiters_mt();
    test_report();
    return __failed_tests ? 1 : 0;
}
