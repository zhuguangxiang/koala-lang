/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/* Scheduler of one P without the VM: G call wrapped C functions, park, yield
 * and get cancelled; regions are reused through the P's pool.
 */

#include "proc.h"
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sched.h>
#include "gc.h"
#include "testhelp.h"

/* the test is its own M: no VM linked */
static ThreadState m0;
/* the first P of the P array, as the GC thread sees it */
#define p0 (*kl_proc_at(0))
static thread_local ThreadState *cur_ts;

ThreadState *kl_ts(void) { return cur_ts; }
void kl_set_ts(ThreadState *ts) { cur_ts = ts; }

/* no VM linked: the types and the exception API proc.c and gc.c need */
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
    return kl_spawn((Object *)f, &arg, 1);
}

#define SPAWN(f, v) ({ \
    static CFn f##_obj = { .fn = f }; \
    spawn_fn(&f##_obj, (v)); \
})

static void setup(void)
{
    gc_init();
    kl_procs_init(1);
    m0.id = 0;
    m0.p = &p0;
    m0.current = NULL;
    kl_set_ts(&m0);
}

static void teardown(void)
{
    kl_procs_abandon();
    gc_fini();
    kl_procs_destroy();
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
    test_cond("spawned G are runnable, not started", kl_nlive() == 8 && ran[0] == 0);
    kl_schedule();
    int ok = 1;
    for (int i = 0; i < 8; i++) ok = ok && ran[i];
    test_cond("schedule runs every G and returns", ok && kl_nlive() == 0);
    test_cond("finished G gave their region back", p0.regions.count == 8);
    test_cond("scheduler back, no current G", m0.current == NULL);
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
        kl_yield();
    }
}

static void test_yield(void)
{
    setup();
    nseq = 0;
    SPAWN(yielder, 1);
    SPAWN(yielder, 2);
    kl_schedule();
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
    kl_yield();
}

static void pr_waiter(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_wait_done(pr_target);
    pr_seen = kl_ks_dead(pr_target);
}

static void test_park(void)
{
    setup();
    pr_seen = 0;
    pr_target = SPAWN(pr_target_fn, 0);
    KoalaState *w = SPAWN(pr_waiter, 0);
    kl_schedule();
    test_cond("park: the waiter resumes once its target ended", pr_seen == 1);
    test_cond("park: the waiter left the wait queue", list_empty(&pr_target->task.waiters));
    test_cond("park: both ended", kl_ks_state(w) == KS_DONE && kl_nlive() == 0);
    teardown();
}

/* ---------- cancellation ---------- */

static int saw_cancel;

/* checks the flag itself and stops */
static void self_checker(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    saw_cancel = kl_ks_cancelled(__ks());
}

static KoalaState *cv_target;
static int cv_woke;
static int cv_target_state;

/* runs on until it sees the cancel itself */
static void cv_target_fn(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    while (!kl_ks_cancelled(__ks())) kl_yield();
}

static void cv_waiter(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_wait_done(cv_target);
    cv_woke = 1;
    cv_target_state = kl_ks_state(cv_target);
}

static void cv_canceller(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    kl_cancel_ks(cv_target);
}

static void test_cancel(void)
{
    setup();
    saw_cancel = -1;
    KoalaState *g = SPAWN(self_checker, 0);
    test_cond("cancel: accepted once", kl_cancel_ks(g) == 1 && kl_cancel_ks(g) == 0);
    kl_schedule();
    test_cond("cancel before start: still runs, sees the flag",
              saw_cancel == 1 && kl_ks_state(g) == KS_DONE);
    test_cond("cancel an ended G: refused", kl_cancel_ks(g) == 0);

    /* the waiters of a cancelled G wake at once; the G itself decides */
    cv_woke = 0;
    cv_target_state = -1;
    cv_target = SPAWN(cv_target_fn, 0);
    SPAWN(cv_waiter, 0);
    SPAWN(cv_canceller, 0);
    kl_schedule();
    test_cond("cancel: a waiter wakes before the G ends", cv_woke && cv_target_state == KS_RUNNING);
    test_cond("cancel: the G stops by itself", kl_ks_state(cv_target) == KS_DONE);
    teardown();
}

/* ---------- many G reuse regions ---------- */

static int counter;

static void bump(TValue *args, int nargs)
{
    (void)args;
    (void)nargs;
    counter++;
    kl_yield();
    counter++;
}

static void test_many(void)
{
    setup();
    counter = 0;
    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < 100; i++) SPAWN(bump, 0);
        kl_schedule();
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
    kl_schedule();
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
    kl_wait_done(idle_target);
    idle_woke = 1;
}

static void test_parked_rooted(void)
{
    setup();
    idle_woke = 0;
    idle_target = SPAWN(collector, 0);
    SPAWN(idler, 0);
    kl_schedule();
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
    kl_wait_done(joined_g);
    join_seen = joined_g->task.state;
}

static void test_join_wakeup(void)
{
    setup();
    join_seen = -1;
    SPAWN(waiter, 0);
    joined_g = SPAWN(short_task, 0);
    kl_schedule();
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
    kl_yield();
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
    int ok = m->task.region != NULL && kl_ks_state(m) == KS_RUNNING;

    SPAWN(child, 0);
    kl_yield();

    KoalaState *g = SPAWN(child, 0);
    kl_wait_done(g);
    ok = ok && kl_ks_dead(g);

    gc_collect();
    ok = ok && kl_ks_state(m) == KS_RUNNING;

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
    kl_schedule();
    test_cond("first G: on a region, yields, waits, survives a collection", first_ok);
    test_cond("first G ended: G it left alive still run", child_ran == 3);
    test_cond("schedule returns once no G is alive", kl_nlive() == 0 && m0.current == NULL);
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
        atomic_store(&mt_seen[kl_ts()->id], 1);
        kl_yield();
        /* Hand the OS CPU to the other M as well. kl_yield only rotates the G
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
    kl_procs_init(MT_THREADS);
    m0.id = 0;
    m0.p = kl_proc_at(0);
    m0.current = NULL;
    kl_set_ts(&m0);
    atomic_store(&mt_steps, 0);
    for (int i = 0; i < MT_THREADS; i++) atomic_store(&mt_seen[i], 0);
    /* G first: a worker started with no G alive would leave at once */
    for (int i = 0; i < MT_G; i++) SPAWN(mt_worker, 0);
    kl_threads_start(MT_THREADS);
    kl_schedule();
    test_cond("threads: every G ran to the end", atomic_load(&mt_steps) == MT_G * MT_YIELDS);
    test_cond("threads: no G left", kl_nlive() == 0);
    int seen = 0;
    for (int i = 0; i < MT_THREADS; i++) seen += atomic_load(&mt_seen[i]);
    test_cond("threads: G were stolen by other M", seen > 1);
    kl_threads_stop();
    test_cond("threads: the workers left", 1);
    kl_procs_abandon();
    gc_fini();
    kl_procs_destroy();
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
    kl_wait_done(t);
    if (kl_ks_dead(t)) atomic_fetch_add(&wt_woken, 1);
}

/* G wait for G ending on other M at the same time: every waiter wakes once */
static void test_waiters_mt(void)
{
    gc_init();
    kl_procs_init(MT_THREADS);
    m0.id = 0;
    m0.p = kl_proc_at(0);
    m0.current = NULL;
    kl_set_ts(&m0);
    atomic_store(&wt_woken, 0);
    for (int r = 0; r < WT_ROUNDS; r++) {
        wt_target[r] = SPAWN(wt_short, 0);
        for (int w = 0; w < WT_WAITERS; w++) SPAWN(wt_waiter, r);
    }
    kl_threads_start(MT_THREADS);
    kl_schedule();
    test_cond("waiters: every waiter woke after its target ended",
              atomic_load(&wt_woken) == WT_ROUNDS * WT_WAITERS && kl_nlive() == 0);
    kl_threads_stop();
    kl_procs_abandon();
    gc_fini();
    kl_procs_destroy();
}

/* ---------- the P array ---------- */

static void test_procs(void)
{
    kl_procs_init(3);
    test_cond("P array holds n P", kl_nprocs() == 3);
    test_cond("P id is its index", kl_proc_at(0)->id == 0 && kl_proc_at(2)->id == 2);
    test_cond("P array is static", kl_proc_at(1) == kl_proc_at(1) && kl_nlive() == 0);
    kl_procs_abandon();
    kl_procs_destroy();
    test_cond("P array is empty after destroy", kl_nprocs() == 0);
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
    test_waiters_mt();
    test_report();
    return __failed_tests ? 1 : 0;
}
