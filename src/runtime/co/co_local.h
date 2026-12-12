/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_CO_LOCAL_H_
#define _KOALA_CO_LOCAL_H_

/* Scheduler internals shared by co_m.c, co_p.c and co_g.c; not installed. */

#include <pthread.h>
#include <stdatomic.h>
#include "co/co.h"

#ifdef __cplusplus
extern "C" {
#endif

/* kept out of libkoala.so's dynamic table: names like schedule/finish are
 * common and could clash with symbols of native packages */
#define CO_HIDDEN __attribute__((visibility("hidden")))

/* shared by every M, under sched.lock unless noted (co_p.c) */
typedef struct _Sched {
    pthread_mutex_t lock;
    /* idle M sleep here until a G is queued */
    pthread_cond_t idle;
    /* kl_m_stop waits here for the workers to leave */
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
} Sched;

extern CO_HIDDEN Sched sched;

/* co_p.c: a G became runnable, wake an idle M to take or steal it */
CO_HIDDEN void wakep(void);

/* co_p.c: runnable G of threads without a P */
CO_HIDDEN void global_runq_put(KoalaState *ks);

/* owner only; inline, hot in spawn/yield/wake */
static inline void runq_push(Processor *p, KoalaState *ks) { wsdq_push(&p->runq, ks); }

/* co_p.c: enter the scheduler on this pthread, on its dedicated stack */
CO_HIDDEN void sched_enter(ThreadState *ts);

/* co_p.c: run G until asked to leave, then return to ts->exit_ctx */
CO_HIDDEN void schedule(ThreadState *ts);

/* co_g.c: record the outcome of a G: DONE, no longer alive */
CO_HIDDEN void finish(KoalaState *ks, TValue result);

/* co_g.c: free frames, args and region of a dead G, not on its own stack */
CO_HIDDEN void release_exec(Processor *p, KoalaState *ks);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_CO_LOCAL_H_ */