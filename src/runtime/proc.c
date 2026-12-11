/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pthread_getattr_np */
#endif
#include "proc.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "excobj.h"
#include "gc.h"
#include "safepoint.h"

#if defined(__has_include)
#if __has_include(<valgrind/valgrind.h>)
#include <valgrind/valgrind.h>
#define KOALA_HAVE_VALGRIND 1
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*---------------------------------------------------------------------------+
 |   G fields                                                                |
 +---------------------------------------------------------------------------*/

static inline void co_set_state(KoalaState *ks, uint32_t state)
{
    __atomic_store_n(&ks->task.state, state, __ATOMIC_RELEASE);
}

/* Give the G a region: VM stack up from mid, C stack down from mid */
static void co_bind_region(KoalaState *ks, Region *r)
{
    ks->task.region = r;
    /* fresh pages are zero, that is nil */
    ks->stack_base = (TValue *)r->mid;
    ks->stack_top = ks->stack_base;
    ks->stack_limit = (TValue *)r->hi;
    ks->stack_size = (int)(r->vm_size / sizeof(TValue));
    /* keep a margin free below the C stack for C helpers; per-region,
     * clamped to half the usable C stack (see region_new) */
    ks->c_stack_limit = r->lo + r->guard + r->c_margin;
}

static void co_unbind_region(Processor *p, KoalaState *ks)
{
    kl_region_recycle(&p->regions, ks->task.region);
    ks->task.region = NULL;
    ks->stack_base = ks->stack_top = ks->stack_limit = NULL;
    ks->stack_size = 0;
    ks->c_stack_limit = NULL;
}

/* copy args: the caller may overwrite them before the G starts */
static void co_set_call(KoalaState *ks, Object *fn, TValue *args, int nargs)
{
    TaskStruct *t = &ks->task;
    t->fn = fn;
    if (nargs > 0) {
        t->args = malloc(nargs * sizeof(TValue));
        memcpy(t->args, args, nargs * sizeof(TValue));
    }
    t->nargs = nargs;
}

static void co_clear_call(KoalaState *ks)
{
    TaskStruct *t = &ks->task;
    if (t->args) free(t->args);
    t->fn = NULL;
    t->args = NULL;
    t->nargs = 0;
}

static void free_frames(CallFrame *cf)
{
    while (cf) {
        CallFrame *back = cf->back;
        free(cf);
        cf = back;
    }
}

/*---------------------------------------------------------------------------+
 |   Scheduler state                                                         |
 +---------------------------------------------------------------------------*/

/* every P, indexed by Processor.id */
static Processor allp[KL_MAX_PROCS];
static int nprocs;

/* worker M: allm[i] holds allp[i]; the main M (0) lives in vm.c */
static ThreadState allm[KL_MAX_PROCS];
static pthread_t allm_tid[KL_MAX_PROCS];
static int nworkers;

/* shared by every M, under sched.lock unless noted */
static struct {
    pthread_mutex_t lock;
    /* idle M sleep here until a G is queued */
    pthread_cond_t idle;
    /* kl_threads_stop waits here for the workers to leave */
    pthread_cond_t exited;
    /* alive G, KoalaState.task.all_link */
    List all;
    int nlive;
    int peak_live;
    /* M sleeping in idle_wait, read without the lock by wakep */
    _Atomic int nidle;
    /* workers out of their loop */
    int nexited;
    /* workers are asked to leave, read without the lock */
    _Atomic int stop;
} sched;

static void deadline_after(struct timespec *t, long ms)
{
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_nsec += ms * 1000000L;
    t->tv_sec += t->tv_nsec / 1000000000L;
    t->tv_nsec %= 1000000000L;
}

/* A G became runnable: wake an idle M to take or steal it */
static void wakep(void)
{
    /* pairs with idle_wait: either it sees the G or this sees it idle */
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&sched.nidle, memory_order_relaxed) == 0) return;
    pthread_mutex_lock(&sched.lock);
    pthread_cond_signal(&sched.idle);
    pthread_mutex_unlock(&sched.lock);
}

/* register a new alive G */
static void add_g(KoalaState *ks)
{
    pthread_mutex_lock(&sched.lock);
    list_push_back(&sched.all, &ks->task.all_link);
    if (++sched.nlive > sched.peak_live) sched.peak_live = sched.nlive;
    pthread_mutex_unlock(&sched.lock);
}

int kl_nlive(void)
{
    pthread_mutex_lock(&sched.lock);
    int n = sched.nlive;
    pthread_mutex_unlock(&sched.lock);
    return n;
}

void kl_procs_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &sched.all) mark(ks);
}

/*---------------------------------------------------------------------------+
 |   Run queues                                                              |
 +---------------------------------------------------------------------------*/

/* runnable G of threads without a P; taken by any P */
static struct {
    pthread_mutex_t lock;
    List q;
    _Atomic int n;
} global_runq;

static void global_runq_init(void)
{
    pthread_mutex_init(&global_runq.lock, NULL);
    init_list(&global_runq.q);
    global_runq.n = 0;
}

static void global_runq_put(KoalaState *ks)
{
    pthread_mutex_lock(&global_runq.lock);
    list_push_back(&global_runq.q, &ks->task.link);
    global_runq.n++;
    pthread_mutex_unlock(&global_runq.lock);
    wakep();
}

static KoalaState *global_runq_get(void)
{
    if (!global_runq.n) return NULL;
    pthread_mutex_lock(&global_runq.lock);
    List *link = list_pop_front(&global_runq.q);
    if (link) global_runq.n--;
    pthread_mutex_unlock(&global_runq.lock);
    return link ? list_entry(link, KoalaState, task.link) : NULL;
}

/* owner only */
static inline void runq_push(Processor *p, KoalaState *ks) { wsdq_push(&p->runq, ks); }

/* take from the top: FIFO for the owner, as for a thief */
static KoalaState *runq_take(WSDeque *dq)
{
    for (;;) {
        void *item;
        WSStatus st = wsdq_steal(dq, &item);
        if (st == WS_OK) return item;
        if (st == WS_EMPTY) return NULL;
    }
}

static inline KoalaState *runnext_get(Processor *p)
{
    return __atomic_load_n(&p->runnext, __ATOMIC_ACQUIRE);
}

/* runnext, then the local runq, then the global runq; stealing comes after */
static KoalaState *runq_pop(Processor *p)
{
    KoalaState *ks;
    if (runnext_get(p) && (ks = __atomic_exchange_n(&p->runnext, NULL, __ATOMIC_ACQ_REL))) {
        return ks;
    }
    if ((ks = runq_take(&p->runq))) return ks;
    return global_runq_get();
}

/* take a G from the runq of another P; runnext is never stolen */
static KoalaState *runq_steal(Processor *p)
{
    for (int i = 1; i < nprocs; i++) {
        KoalaState *ks = runq_take(&allp[(p->id + i) % nprocs].runq);
        if (ks) return ks;
    }
    return NULL;
}

static KoalaState *find_runnable(Processor *p)
{
    KoalaState *ks = runq_pop(p);
    return ks ? ks : runq_steal(p);
}

/* any runnable G on any P */
static int has_work(void)
{
    if (global_runq.n) return 1;
    for (int i = 0; i < nprocs; i++) {
        if (runnext_get(&allp[i]) || !wsdq_empty(&allp[i].runq)) return 1;
    }
    return 0;
}

/*---------------------------------------------------------------------------+
 |   Switching                                                               |
 +---------------------------------------------------------------------------*/

/* Release the lock a G parked with: it is saved now. Runs on the scheduler
 * stack; once released, ks may be woken and run on another M
 */
static void park_unlock(KoalaState *ks)
{
    pthread_mutex_t *lock = ks->wait.lock;
    if (lock) {
        ks->wait.lock = NULL;
        pthread_mutex_unlock(lock);
    }
}

/* Free frames, args and region of a dead G, not on its own stack */
static void release_exec(Processor *p, KoalaState *ks)
{
    free_frames(ks->cf);
    ks->cf = NULL;
    free_frames(ks->cf_cache);
    ks->cf_cache = NULL;
    ks->shadow = NULL;
    co_clear_call(ks);
    co_unbind_region(p, ks);
}

/* Record the outcome: DONE, no longer alive. Its stack is freed by the
 * scheduler once it switched back
 */
static void finish(KoalaState *ks, TValue result)
{
    TaskStruct *t = &ks->task;
    t->result = result;
    co_set_state(ks, KS_DONE);
    pthread_mutex_lock(&sched.lock);
    list_remove(&t->all_link);
    sched.nlive--;
    pthread_mutex_unlock(&sched.lock);
}

/* PARKED -> RUNNING, into runnext of the current P (the global runq without
 * a P); the caller holds the lock of the wait queue. Not PARKED: ignored
 */
static void unpark(KoalaState *ks)
{
    if (kl_ks_state(ks) != KS_PARKED) return;
    list_remove(&ks->wait.link);
    co_set_state(ks, KS_RUNNING);
    ThreadState *ts = kl_ts();
    Processor *p = NULL;
    if (ts) p = ts->p;
    if (!p) {
        global_runq_put(ks);
        return;
    }
    KoalaState *old = __atomic_exchange_n(&p->runnext, ks, __ATOMIC_ACQ_REL);
    if (old) runq_push(p, old);
    wakep();
}

/* Wake every G parked on queue; the caller holds its lock */
void kl_unpark_all(List *queue)
{
    KoalaState *g;
    while ((g = list_first(queue, KoalaState, wait.link))) unpark(g);
}

/* No runnable G: sleep until one is queued. Every M leaves once no G is
 * alive: the first to see it sets stop. With G alive but none runnable it
 * sleeps on, the process does not end while a G is alive. Returns 0 to leave
 */
static int idle_wait(void)
{
    /* stopped as far as the GC is concerned */
    kl_enter_safepoint();
    pthread_mutex_lock(&sched.lock);
    atomic_fetch_add(&sched.nidle, 1);
    while (!atomic_load(&sched.stop) && !has_work()) {
        if (sched.nlive == 0) {
            atomic_store(&sched.stop, 1);
            pthread_cond_broadcast(&sched.idle);
            break;
        }
        struct timespec t;
        deadline_after(&t, 10);
        pthread_cond_timedwait(&sched.idle, &sched.lock, &t);
    }
    atomic_fetch_sub(&sched.nidle, 1);
    int stop = atomic_load(&sched.stop);
    pthread_mutex_unlock(&sched.lock);
    /* stops here if a GC is running, before touching anything */
    kl_leave_safepoint();
    return !stop;
}

/* The scheduler of an M, on its dedicated stack below ts->sched_sp */
static void schedule(ThreadState *ts);

/* Leave the current G: save its context and switch to the scheduler stack top
 * (ts->sched_sp), which runs fn(cur) on the M's dedicated scheduler stack. The
 * G's stack is vacated before fn runs, so fn may enqueue the G exactly as
 * kl_spawn does. Returns here when the G is resumed, maybe on another M
 */
static void mcall(ThreadState *ts, KoalaState *cur, void (*fn)(KoalaState *))
{
    /* no scheduler stack to go back to: a misuse, not a state of the program */
    if (!ts->sched_sp) panic("sched: no scheduler stack to return to");
    FiberContext go;
    kl_fiber_init(&go, ts->sched_sp, (void (*)(void *))fn, cur);
    ts->current = NULL;
    kl_fiber_switch(&cur->task.ctx, &go);
}

/* yield, on the scheduler stack: the same two lines as kl_spawn, then schedule */
static void yield_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_ts();
    runq_push(ts->p, cur);
    wakep();
    schedule(ts);
}

/* park, on the scheduler stack: the G is saved, its lock goes, then schedule */
static void park_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_ts();
    park_unlock(cur);
    schedule(ts);
}

/* end, on the scheduler stack: free the G's stack at once, then schedule */
static void done_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_ts();
    release_exec(ts->p, cur);
    schedule(ts);
}

/* Run G until asked to leave, then return to the frame that entered the
 * scheduler (ts->exit_ctx). A G never returns here: it leaves via mcall
 */
static void schedule(ThreadState *ts)
{
    Processor *p = ts->p;
    for (;;) {
        kl_safepoint_poll();
        if (atomic_load(&sched.stop)) break;
        KoalaState *next = find_runnable(p);
        if (next) {
            next->ts = ts;
            ts->current = next;
            p->stats.switches++;
            FiberContext dead;
            kl_fiber_switch(&dead, &next->task.ctx);
            panic("sched: a G returned into schedule");
        }
        if (!idle_wait()) break;
    }
    /* no G alive, or asked to stop: back to kl_schedule / m_main */
    FiberContext dead;
    kl_fiber_switch(&dead, ts->exit_ctx);
    panic("sched: schedule returned");
}

/* Enter the scheduler on this pthread. The scheduler runs on its own dedicated
 * stack (like Go's g0), so a G leaving its stack lands at a fixed top that no
 * other C code touches. The return point (ret) stays on the pthread stack and
 * is restored once no G is alive
 */
static void __attribute__((noinline)) sched_enter(ThreadState *ts)
{
    FiberContext ret;
    ts->exit_ctx = &ret;
    size_t sz = 256 * 1024;
    void *lo =
        mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (lo == MAP_FAILED) panic("sched: cannot map the scheduler stack");
    ts->sched_stack_lo = lo;
    ts->sched_stack_size = sz;
    ts->sched_sp = (void *)((uintptr_t)lo + sz);
#ifdef KOALA_HAVE_VALGRIND
    int vg_id = VALGRIND_STACK_REGISTER(lo, (char *)lo + sz);
#endif
    FiberContext go;
    kl_fiber_init(&go, ts->sched_sp, (void (*)(void *))schedule, ts);
    kl_fiber_switch(&ret, &go);
    /* schedule returned: no G is alive */
#ifdef KOALA_HAVE_VALGRIND
    VALGRIND_STACK_DEREGISTER(vg_id);
#endif
    munmap(lo, sz);
    ts->sched_stack_lo = NULL;
    ts->sched_stack_size = 0;
    ts->sched_sp = NULL;
    ts->exit_ctx = NULL;
}

void kl_schedule(void)
{
    ThreadState *ts = kl_ts();
    ASSERT(ts->current == NULL);
    /* a new round: the last one left stop set once its G were gone */
    atomic_store(&sched.stop, 0);
    /* the same scheduler as every M: returns once no G is alive */
    sched_enter(ts);
}

/*---------------------------------------------------------------------------+
 |   Core API                                                                |
 +---------------------------------------------------------------------------*/

int kl_park(int reason, List *queue, pthread_mutex_t *lock)
{
    KoalaState *cur = __ks();
    /* only a RUNNING G parks; anything else is ignored */
    if (kl_ks_state(cur) != KS_RUNNING) {
        pthread_mutex_unlock(lock);
        return KL_PARK_OK;
    }
    WaitStruct *w = &cur->wait;
    list_push_back(queue, &w->link);
    w->reason = reason;
    w->result = KL_PARK_OK;
    /* released by the scheduler once this G is saved */
    w->lock = lock;
    co_set_state(cur, KS_PARKED);
    mcall(kl_ts(), cur, park_on_sched);

    /* woken, maybe on another M */
    w->reason = 0;
    return w->result;
}

void kl_yield(void)
{
    /* leave the stack, then enqueue and wake an idle M, as kl_spawn does */
    mcall(kl_ts(), __ks(), yield_on_sched);
}

/* entry of every G: call fn, record the outcome, wake waiters; never returns */
static void co_main(void *arg)
{
    KoalaState *ks = arg;

    TaskStruct *t = &ks->task;

    /* a cancel does not stop it: the G checks the flag itself */
    TValue ret;
    if (IS_CFUNC(t->fn)) {
        ret = ((CFuncObject *)t->fn)->func(NULL, t->args, t->nargs);
    } else {
        ret = kl_call_code(t->fn, t->args, t->nargs);
    }

    /* the args are in the G's frame by now */
    co_clear_call(ks);

    if (is_error(&ret)) {
        /* an uncaught exception ends this G only: printed, no result */
        Object *exc = pop_exc();
        flockfile(stdout);
        print_exc_and_free(exc);
        funlockfile(stdout);
        ret = nil_value;
    }
    pthread_mutex_lock(&t->lock);
    finish(ks, ret);
    kl_unpark_all(&t->waiters);
    pthread_mutex_unlock(&t->lock);
    /* the scheduler frees the stack once this G left it */
    mcall(kl_ts(), ks, done_on_sched);
    panic("sched: a finished G was resumed");
}

static KoalaState *spawn_with_region(Object *fn, TValue *args, int nargs, Region *r)
{
    ThreadState *ts = kl_ts();
    Processor *p = ts->p;
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &task_type, 0);
    ks->ts = ts;
    co_bind_region(ks, r);
    co_set_call(ks, fn, args, nargs);
    co_set_state(ks, KS_RUNNING);
    init_list(&ks->task.link);
    init_list(&ks->wait.link);
    pthread_mutex_init(&ks->task.lock, NULL);
    init_list(&ks->task.waiters);
    init_list(&ks->task.group_link);
    kl_fiber_init(&ks->task.ctx, r->mid, co_main, ks);

    add_g(ks);
    p->stats.spawned++;
    runq_push(p, ks);
    wakep();
    return ks;
}

KoalaState *kl_spawn(Object *fn, TValue *args, int nargs)
{
    Region *r = kl_region_get(&kl_ts()->p->regions);
    if (!r) panic("sched: out of memory for a new G");
    return spawn_with_region(fn, args, nargs, r);
}

/* the first G: its own larger C stack (KOALA_MAIN_CSTACK), never pooled */
KoalaState *kl_spawn_main(Object *fn, TValue *args, int nargs)
{
    Region *r = kl_region_new_main();
    if (!r) panic("sched: out of memory for the main G");
    return spawn_with_region(fn, args, nargs, r);
}

int kl_cancel_ks(KoalaState *ks)
{
    if (!ks) return 0;
    pthread_mutex_lock(&ks->task.lock);
    if (kl_ks_dead(ks) || kl_ks_cancelled(ks)) {
        pthread_mutex_unlock(&ks->task.lock);
        return 0;
    }
    __atomic_store_n(&ks->task.cancel, 1, __ATOMIC_RELEASE);
    /* the G is not woken; its result will not be waited for */
    kl_unpark_all(&ks->task.waiters);
    pthread_mutex_unlock(&ks->task.lock);
    return 1;
}

void kl_wait_done(KoalaState *t)
{
    pthread_mutex_lock(&t->task.lock);
    if (kl_ks_dead(t) || kl_ks_cancelled(t)) {
        pthread_mutex_unlock(&t->task.lock);
        return;
    }
    /* the lock goes once this G is switched away: the end or cancel of t,
     * taking the lock, finds it parked
     */
    kl_park(WAIT_JOIN, &t->task.waiters, &t->task.lock);
}

/*---------------------------------------------------------------------------+
 |   Lifetime                                                                |
 +---------------------------------------------------------------------------*/

static void proc_init(Processor *p, int id)
{
    memset(p, 0, sizeof(*p));
    p->id = id;
    wsdq_init(&p->runq, 64);
    gc_mcache_init(&p->mc, id);
}

void kl_procs_init(int n)
{
    if (n < 1 || n > KL_MAX_PROCS) panic("sched: %d P, must be 1..%d", n, KL_MAX_PROCS);
    pthread_mutex_init(&sched.lock, NULL);
    pthread_cond_init(&sched.idle, NULL);
    pthread_cond_init(&sched.exited, NULL);
    init_list(&sched.all);
    sched.nlive = 0;
    sched.peak_live = 0;
    sched.nidle = 0;
    sched.nexited = 0;
    sched.stop = 0;
    global_runq_init();
    /* read once here, before any worker M exists */
    kl_co_config();
    for (int i = 0; i < n; i++) proc_init(&allp[i], i);
    nprocs = n;
}

int kl_nprocs(void) { return nprocs; }

Processor *kl_proc_at(int id)
{
    ASSERT(id >= 0 && id < nprocs);
    return &allp[id];
}

/* a worker M: schedules on its own pthread stack */
static void *m_main(void *arg)
{
    ThreadState *ts = arg;
    kl_set_ts(ts);
    sched_enter(ts);
    /* gone: counted as stopped until kl_threads_stop rebalances */
    kl_enter_safepoint();
    pthread_mutex_lock(&sched.lock);
    sched.nexited++;
    pthread_cond_broadcast(&sched.exited);
    pthread_mutex_unlock(&sched.lock);
    return NULL;
}

void kl_threads_start(int n)
{
    ASSERT(n == nprocs);
    for (int i = 1; i < n; i++) {
        ThreadState *ts = &allm[i];
        memset(ts, 0, sizeof(*ts));
        ts->id = i;
        ts->p = &allp[i];
        if (pthread_create(&allm_tid[i], NULL, m_main, ts) != 0) {
            panic("sched: cannot start thread %d", i);
        }
    }
    nworkers = n - 1;
}

void kl_threads_stop(void)
{
    if (!nworkers) return;
    /* the workers leave by themselves once no G is alive (idle_wait); stop
     * is set again for a caller leaving with G alive, e.g. a test
     */
    pthread_mutex_lock(&sched.lock);
    atomic_store(&sched.stop, 1);
    pthread_cond_broadcast(&sched.idle);
    while (sched.nexited < nworkers) pthread_cond_wait(&sched.exited, &sched.lock);
    pthread_mutex_unlock(&sched.lock);
    for (int i = 1; i <= nworkers; i++) pthread_join(allm_tid[i], NULL);
    /* they were counted as stopped since they left */
    for (int i = 0; i < nworkers; i++) kl_leave_safepoint();
    nworkers = 0;
}

void kl_procs_abandon(void)
{
    /* G still queued, parked or never started are dropped without running */
    for (int i = 0; i < nprocs; i++) {
        allp[i].runnext = NULL;
        while (runq_take(&allp[i].runq)) continue;
    }
    while (global_runq_get()) continue;
    KoalaState *ks;
    while ((ks = list_first(&sched.all, KoalaState, task.all_link))) {
        list_remove(&ks->wait.link);
        /* waiters are dropped too: nobody is woken */
        finish(ks, nil_value);
        release_exec(&allp[0], ks);
    }

    if (getenv("KOALA_CO_STATS")) {
        uint64_t spawned = 0, switches = 0;
        for (int i = 0; i < nprocs; i++) {
            spawned += allp[i].stats.spawned;
            switches += allp[i].stats.switches;
        }
        fprintf(stderr, "co: spawned %llu, peak live %d, switches %llu\n",
                (unsigned long long)spawned, sched.peak_live, (unsigned long long)switches);
    }
}

void kl_procs_destroy(void)
{
    for (int i = 0; i < nprocs; i++) {
        wsdq_fini(&allp[i].runq);
        kl_region_pool_fini(&allp[i].regions);
    }
    nprocs = 0;
}

#ifdef __cplusplus
}
#endif
