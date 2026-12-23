/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 *
 * P: scheduling resources and the scheduler loop shared by every M.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* MAP_ANONYMOUS, MAP_STACK */
#endif
#include "co_local.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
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

/* every P, indexed by Processor.id; reached through kl_p_at / kl_p_count */
static Processor allp[KL_MAX_PROCS];
static int nprocs;

/* shared by every M, under sched.lock unless noted */
Sched sched;

static void deadline_after(struct timespec *t, long ms)
{
    clock_gettime(CLOCK_REALTIME, t);
    t->tv_nsec += ms * 1000000L;
    t->tv_sec += t->tv_nsec / 1000000000L;
    t->tv_nsec %= 1000000000L;
}

/* A G became runnable: wake an idle M to take or steal it */
void wakep(void)
{
    /* pairs with idle_wait: either it sees the G or this sees it idle */
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&sched.nidle, memory_order_relaxed) == 0) return;
    pthread_mutex_lock(&sched.lock);
    pthread_cond_signal(&sched.idle);
    pthread_mutex_unlock(&sched.lock);
}

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &sched.all) mark(ks);
}

/*
 * CMS GC-thread channel (§5): under sched.lock, claim the frozen stacks of alive
 * G whose snapshot epoch lags `snap_epoch` (CAS gc_scanning 0->1) and collect the
 * claimed G into out. The lock pairs with finish()/release_exec: a G claimed here
 * cannot be freed until the GC releases the claim, so the caller may scan out[]
 * after unlocking without racing a recycled stack. Running G carry the current
 * epoch (scanned at STW-1) and are skipped. Returns the number claimed.
 */
int kl_g_claim_frozen(KoalaState **out, int max, uint32_t snap_epoch)
{
    int n = 0;
    pthread_mutex_lock(&sched.lock);
    KoalaState *ks;
    list_foreach(ks, task.all_link, &sched.all) {
        if (n >= max) break;
        if (atomic_load_explicit(&ks->gc_epoch, memory_order_acquire) == snap_epoch) continue;
        if (!ks->stack_base) continue;
        /* claim + stale-epoch re-check (issue gh-150), see kl_g_claim_try */
        if (kl_g_claim_try(ks, snap_epoch)) out[n++] = ks;
    }
    pthread_mutex_unlock(&sched.lock);
    return n;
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

void global_runq_put(KoalaState *ks)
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

/* Run G until asked to leave, then return to the frame that entered the
 * scheduler (ts->exit_ctx). A G never returns here: it leaves via mcall
 */
void schedule(ThreadState *ts)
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
            /* cms: cover the resumed G's stack before it runs (§5 switch-in channel) */
            gc_stack_scan_switch_in(next);
            FiberContext dead;
            kl_g_ctx_switch(&dead, &next->task.ctx);
            panic("sched: a G returned into schedule");
        }
        if (!idle_wait()) break;
    }
    /* no G alive, or asked to stop: back to kl_p_schedule / m_main */
    FiberContext dead;
    kl_g_ctx_switch(&dead, ts->exit_ctx);
    panic("sched: schedule returned");
}

/* Enter the scheduler on this pthread. The scheduler runs on its own dedicated
 * stack (like Go's g0), so a G leaving its stack lands at a fixed top that no
 * other C code touches. The return point (ret) stays on the pthread stack and
 * is restored once no G is alive
 */
void __attribute__((noinline)) sched_enter(ThreadState *ts)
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
    kl_g_ctx_init(&go, ts->sched_sp, (void (*)(void *))schedule, ts);
    kl_g_ctx_switch(&ret, &go);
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

void kl_p_schedule(void)
{
    ThreadState *ts = kl_m_current();
    ASSERT(ts->current == NULL);
    /* a new round: the last one left stop set once its G were gone */
    atomic_store(&sched.stop, 0);
    /* the same scheduler as every M: returns once no G is alive */
    sched_enter(ts);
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

void kl_p_init(int n)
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
    kl_g_config();
    for (int i = 0; i < n; i++) proc_init(&allp[i], i);
    nprocs = n;
}

int kl_p_count(void) { return nprocs; }

Processor *kl_p_at(int id)
{
    ASSERT(id >= 0 && id < nprocs);
    return &allp[id];
}

void kl_p_abandon(void)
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

void kl_p_destroy(void)
{
    for (int i = 0; i < nprocs; i++) {
        wsdq_fini(&allp[i].runq);
        kl_g_stack_pool_fini(&allp[i].regions);
    }
    nprocs = 0;
}

#ifdef __cplusplus
}
#endif
