/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 *
 * M: one per P. allm[0] is the main pthread's M, allm[1..] are worker
 * pthreads. The current-M accessors kl_m_current / kl_m_set_current live
 * in vm.c.
 */

#include "co_local.h"
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include "safepoint.h"

#ifdef __cplusplus
extern "C" {
#endif

/* every M: allm[i] holds allp[i]; allm[0] is the main pthread */
static ThreadState allm[KL_MAX_PROCS];
static int nworkers;

void kl_m_init(void)
{
    ThreadState *ts = &allm[0];
    memset(ts, 0, sizeof(*ts));
    ts->id = 0;
    ts->p = kl_p_at(0);
    ts->tid = pthread_self();
    kl_m_set_current(ts);
}

void kl_m_fini(void)
{
    allm[0].p = NULL;
    kl_m_set_current(NULL);
}

/* a worker M: schedules on its own pthread stack */
static void *m_main(void *arg)
{
    ThreadState *ts = arg;
    kl_m_set_current(ts);
    sched_enter(ts);
    /* gone: counted as stopped until kl_m_stop rebalances */
    kl_enter_safepoint();
    pthread_mutex_lock(&sched.lock);
    sched.nexited++;
    pthread_cond_broadcast(&sched.exited);
    pthread_mutex_unlock(&sched.lock);
    return NULL;
}

void kl_m_start(int n)
{
    ASSERT(n == kl_p_count());
    for (int i = 1; i < n; i++) {
        ThreadState *ts = &allm[i];
        memset(ts, 0, sizeof(*ts));
        ts->id = i;
        ts->p = kl_p_at(i);
        if (pthread_create(&ts->tid, NULL, m_main, ts) != 0) {
            panic("sched: cannot start thread %d", i);
        }
    }
    nworkers = n - 1;
}

void kl_m_stop(void)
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
    for (int i = 1; i <= nworkers; i++) pthread_join(allm[i].tid, NULL);
    /* they were counted as stopped since they left */
    for (int i = 0; i < nworkers; i++) kl_leave_safepoint();
    nworkers = 0;
}

#ifdef __cplusplus
}
#endif
