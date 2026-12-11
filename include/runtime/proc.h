/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_PROC_H_
#define _KOALA_PROC_H_

#include "gc.h"
#include "vm.h"
#include "wsdeque.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Cooperative M-P-G scheduler: one M (pthread) per P, each P has a lock-free
 * runq (Chase-Lev: the owner pushes, the owner and thieves take); a global
 * runq for threads without a P; an idle M sleeps until a G is queued.
 *
 * G states: RUNNING (on an M, or in a run queue), PARKED (on one wait queue),
 * DONE. A G leaves its stack via mcall: its context is saved and the scheduler
 * runs on the M's pthread stack, where yield enqueues the G and wakes an idle M
 * exactly as spawn does, park releases the G's lock, and end frees its stack.
 * The interface: spawn, yield, park.
 */

/* kl_park results */
#define KL_PARK_OK     0 /* woken */
#define KL_PARK_CLOSED 2 /* channel closed */

/* kl_park reasons */
#define WAIT_CHAN_SEND 1
#define WAIT_CHAN_RECV 2
#define WAIT_JOIN      3
#define WAIT_GROUP     4
#define WAIT_MUTEX     5

/* max number of P, fixed at compile time */
#ifndef KL_MAX_PROCS
#define KL_MAX_PROCS 256
#endif

/* P: scheduling resources, held by one M */
typedef struct _Processor {
    /* runnable G: the owner pushes at the bottom, the owner and thieves take
     * from the top (FIFO), no lock (Chase-Lev)
     */
    WSDeque runq;
    /* a G just woken on this P, run before runq; owner only */
    KoalaState *runnext;
    /* index in the P array */
    int id;
    /* free regions for new G */
    RegionPool regions;
    /* per-P GC span cache, written by the owner only */
    MCache mc;
    /* printed at exit with KOALA_CO_STATS */
    struct {
        uint64_t switches;
        uint64_t spawned;
    } stats;
} Processor;

/* P of the current M */
static inline Processor *kl_proc(void) { return kl_ts()->p; }

/* KS_* */
static inline uint32_t kl_ks_state(KoalaState *ks) { return ks->task.state; }

/* its function ended */
static inline int kl_ks_dead(KoalaState *ks) { return ks->task.state >= KS_DONE; }

/* Initialize the first n P of the P array */
void kl_procs_init(int n);

/* Start an M for every P but the first (the main pthread's) */
void kl_threads_start(int n);

/* Ask the worker M to leave and join them, at exit */
void kl_threads_stop(void);

/* Drop every alive G without running it, at exit before gc_fini */
void kl_procs_abandon(void);

/* Free the region pools and runqs, at exit after gc_fini */
void kl_procs_destroy(void);

/* number of alive G */
int kl_nlive(void);

/* GC roots: mark every alive G */
void kl_procs_mark(void (*mark)(void *));

/* number of P in use */
int kl_nprocs(void);

/* P with index id */
Processor *kl_proc_at(int id);

/* The calling pthread schedules as every M, on its own stack; returns once
 * no G is alive. The first G is spawned before, like any other
 */
void kl_schedule(void);

/* Create a runnable G calling fn(args); args are copied */
KoalaState *kl_spawn(Object *fn, TValue *args, int nargs);

/* Create the first (main) G: like kl_spawn, but on its own larger C stack
 * (KOALA_MAIN_CSTACK, default 8M) that is never pooled */
KoalaState *kl_spawn_main(Object *fn, TValue *args, int nargs);

/* Suspend the current G on queue, reason is WAIT_*; returns KL_PARK_*. lock
 * guards queue, held by the caller; released once the G is switched away.
 * Ignored (lock released, no switch) unless the G is RUNNING
 */
int kl_park(int reason, List *queue, pthread_mutex_t *lock);

/* Wake every G parked on queue; the caller holds its lock */
void kl_unpark_all(List *queue);

/* Park the current G until t ended or was cancelled; at once if it already is */
void kl_wait_done(KoalaState *t);

/* Leave the G, then enqueue it and wake an idle M, as spawn does; when it runs
 * again is up to the scheduler
 */
void kl_yield(void);

/* Request a G to cancel: only a flag, the G checks it and decides whether to
 * stop; whoever waits for its result is woken. 0 when it already ended or was
 * cancelled
 */
int kl_cancel_ks(KoalaState *ks);

/* a cancel was requested */
static inline int kl_ks_cancelled(KoalaState *ks)
{
    return __atomic_load_n(&ks->task.cancel, __ATOMIC_ACQUIRE) != 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_PROC_H_ */
