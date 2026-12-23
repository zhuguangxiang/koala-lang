/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 *
 * G: spawn, park, yield, cancel and wait; the G leaves its stack via mcall.
 */

#include "co_local.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "excobj.h"
#include "gc.h"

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
    kl_g_stack_recycle(&p->regions, ks->task.region);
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

/* register a new alive G */
static void add_g(KoalaState *ks)
{
    pthread_mutex_lock(&sched.lock);
    list_push_back(&sched.all, &ks->task.all_link);
    if (++sched.nlive > sched.peak_live) sched.peak_live = sched.nlive;
    pthread_mutex_unlock(&sched.lock);
}

int kl_g_nlive(void)
{
    pthread_mutex_lock(&sched.lock);
    int n = sched.nlive;
    pthread_mutex_unlock(&sched.lock);
    return n;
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
void release_exec(Processor *p, KoalaState *ks)
{
    /*
     * cms: the GC thread may hold a claim scanning this stack (§5); wait it out
     * before the region is recycled, so it never reads a freed stack
     */
    gc_stack_wait_scan(ks);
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
void finish(KoalaState *ks, TValue result)
{
    TaskStruct *t = &ks->task;
    /* seqlock publish: the GC may double-read result during CO_MARK (B1-R) */
    gc_wb_store_one(&t->result, result);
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
    if (kl_g_state(ks) != KS_PARKED) return;
    list_remove(&ks->wait.link);
    co_set_state(ks, KS_RUNNING);
    ThreadState *ts = kl_m_current();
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
void kl_g_unpark_all(List *queue)
{
    KoalaState *g;
    while ((g = list_first(queue, KoalaState, wait.link))) unpark(g);
}

/* Leave the current G: save its context and switch to the scheduler stack top
 * (ts->sched_sp), which runs fn(cur) on the M's dedicated scheduler stack. The
 * G's stack is vacated before fn runs, so fn may enqueue the G exactly as
 * kl_g_spawn does. Returns here when the G is resumed, maybe on another M
 */
static void mcall(ThreadState *ts, KoalaState *cur, void (*fn)(KoalaState *))
{
    /* no scheduler stack to go back to: a misuse, not a state of the program */
    if (!ts->sched_sp) panic("sched: no scheduler stack to return to");
    FiberContext go;
    kl_g_ctx_init(&go, ts->sched_sp, (void (*)(void *))fn, cur);
    ts->current = NULL;
    kl_g_ctx_switch(&cur->task.ctx, &go);
}

/* yield, on the scheduler stack: the same two lines as kl_g_spawn, then schedule */
static void yield_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_m_current();
    runq_push(ts->p, cur);
    wakep();
    schedule(ts);
}

/* park, on the scheduler stack: the G is saved, its lock goes, then schedule */
static void park_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_m_current();
    park_unlock(cur);
    schedule(ts);
}

/* end, on the scheduler stack: free the G's stack at once, then schedule */
static void done_on_sched(KoalaState *cur)
{
    ThreadState *ts = kl_m_current();
    release_exec(ts->p, cur);
    schedule(ts);
}

/*---------------------------------------------------------------------------+
 |   Core API                                                                |
 +---------------------------------------------------------------------------*/

int kl_g_park(int reason, List *queue, pthread_mutex_t *lock)
{
    KoalaState *cur = __ks();
    /* only a RUNNING G parks; anything else is ignored */
    if (kl_g_state(cur) != KS_RUNNING) {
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
    mcall(kl_m_current(), cur, park_on_sched);

    /* woken, maybe on another M */
    w->reason = 0;
    return w->result;
}

void kl_g_yield(void)
{
    /* leave the stack, then enqueue and wake an idle M, as kl_g_spawn does */
    mcall(kl_m_current(), __ks(), yield_on_sched);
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
    kl_g_unpark_all(&t->waiters);
    pthread_mutex_unlock(&t->lock);
    /* the scheduler frees the stack once this G left it */
    mcall(kl_m_current(), ks, done_on_sched);
    panic("sched: a finished G was resumed");
}

static KoalaState *spawn_with_region(Object *fn, TValue *args, int nargs, Region *r)
{
    ThreadState *ts = kl_m_current();
    Processor *p = ts->p;
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &task_type, 0);
    ks->ts = ts;
    co_bind_region(ks, r);
    co_set_call(ks, fn, args, nargs);
    co_set_state(ks, KS_RUNNING);
    gc_g_spawn_epoch(ks);
    init_list(&ks->task.link);
    init_list(&ks->wait.link);
    pthread_mutex_init(&ks->task.lock, NULL);
    init_list(&ks->task.waiters);
    init_list(&ks->task.group_link);
    kl_g_ctx_init(&ks->task.ctx, r->mid, co_main, ks);

    add_g(ks);
    p->stats.spawned++;
    runq_push(p, ks);
    wakep();
    return ks;
}

KoalaState *kl_g_spawn(Object *fn, TValue *args, int nargs)
{
    Region *r = kl_g_stack_get(&kl_m_current()->p->regions);
    if (!r) panic("sched: out of memory for a new G");
    return spawn_with_region(fn, args, nargs, r);
}

/* the first G: its own larger C stack (KOALA_MAIN_CSTACK), never pooled */
KoalaState *kl_g_spawn_main(Object *fn, TValue *args, int nargs)
{
    Region *r = kl_g_stack_new_main();
    if (!r) panic("sched: out of memory for the main G");
    return spawn_with_region(fn, args, nargs, r);
}

int kl_g_cancel(KoalaState *ks)
{
    if (!ks) return 0;
    pthread_mutex_lock(&ks->task.lock);
    if (kl_g_dead(ks) || kl_g_cancelled(ks)) {
        pthread_mutex_unlock(&ks->task.lock);
        return 0;
    }
    __atomic_store_n(&ks->task.cancel, 1, __ATOMIC_RELEASE);
    /* the G is not woken; its result will not be waited for */
    kl_g_unpark_all(&ks->task.waiters);
    pthread_mutex_unlock(&ks->task.lock);
    return 1;
}

void kl_g_wait(KoalaState *t)
{
    pthread_mutex_lock(&t->task.lock);
    if (kl_g_dead(t) || kl_g_cancelled(t)) {
        pthread_mutex_unlock(&t->task.lock);
        return;
    }
    /* the lock goes once this G is switched away: the end or cancel of t,
     * taking the lock, finds it parked
     */
    kl_g_park(WAIT_JOIN, &t->task.waiters, &t->task.lock);
}

#ifdef __cplusplus
}
#endif
