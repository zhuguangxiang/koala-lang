/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_VM_H_
#define _KOALA_VM_H_

#include <pthread.h>
#include <stdatomic.h>
#include "co/co_internal.h"
#include "list.h"
#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/* call stack frame information */
typedef struct _CallFrame {
    /* call stack back frame */
    struct _CallFrame *back;

    /* point back to KoalaState */
    struct _KoalaState *ks;

    /* code for this call */
    CodeObject *code;

    /* module */
    Object *module;

    /* program counter for this call */
    uint32_t pc;

    /* number of locals(include parameters) */
    int nlocals;

    /* locals */
    TValue *locals;

    /* frames replaced by tail calls to other functions, for traceback */
    int tailcalls;
} CallFrame;

/*
 * M-P-G model, as Go's scheduler:
 *
 *   M  ThreadState  one pthread
 *   P  Processor    run queue and region pool (co/co.h)
 *   G  KoalaState   one coroutine, also the Task object
 */

struct _ThreadState;
struct _ShadowStack;
struct _GroupObject;
struct _Processor;

/* KoalaState.task.state, dead from KS_DONE on */
#define KS_RUNNING   0 /* running on an M, or in a run queue */
#define KS_PARKED    1 /* in kl_g_park, on one wait queue */
#define KS_DONE      2 /* its function ended; task.result, nil after an exception */

/* Parking of a G (Go's sudog), see kl_g_park */
typedef struct _WaitStruct {
    /* on the wait queue of the object waited for */
    List link;
    /* WAIT_* */
    int reason;
    /* KL_PARK_* */
    int result;
    /* lock of the wait queue, held from kl_g_park until the scheduler has
     * switched away from this G; NULL if none
     */
    pthread_mutex_t *lock;
} WaitStruct;

/* Task of a G: kept until the G is collected; region and args freed when it finishes */
typedef struct _TaskStruct {
    /* on the global runq while queued there */
    List link;
    /* on Processor.all while alive */
    List all_link;
    /* KS_* */
    uint32_t state;
    /* 1 once a cancel was requested; the G itself decides whether to stop */
    uint32_t cancel;

    /* saved context */
    FiberContext ctx;

    /* C stack + VM stack, NULL once finished */
    Region *region;

    /* fn(args), args are mm-allocated */
    Object *fn;
    TValue *args;
    int nargs;

    /* when KS_DONE */
    TValue result;

    /* guards waiters and the end/cancel of this G (state DONE, cancel) */
    pthread_mutex_t lock;
    /* G waiting for this one to end or be cancelled, KoalaState.wait.link */
    List waiters;

    /* owning group, NULL when none */
    struct _GroupObject *group;
    /* on group->children */
    List group_link;
} TaskStruct;

/* G: one coroutine, also the Task object (OBJECT_HEAD first) */
typedef struct _KoalaState {
    OBJECT_HEAD

    /* top call stack frame */
    CallFrame *cf;
    /* depth of call frames */
    int depth;

    /* stack size */
    int stack_size;
    /* base stack pointer */
    TValue *stack_base;

    /* stack top pointer */
    TValue *stack_top;
    /* stack_base + stack_size, read by JIT code to check the stack */
    TValue *stack_limit;
    /* lowest native stack address for interpreter and JIT calls */
    char *c_stack_limit;

    /* call frame cache */
    CallFrame *cf_cache;

    /* exception being raised */
    Object *exc;

    /* the M running (or last ran) this G */
    struct _ThreadState *ts;

    /* native temporary roots (shadowstack.h) */
    struct _ShadowStack *shadow;

    /*
     * CMS lazy stack scan (§5): gc_epoch is the collection snapshot cycle that
     * already covered this G's stack; gc_scanning is a claim flag held (1) while
     * the GC thread scans the stack. The scheduler switch-in channel and
     * release_exec synchronize on gc_scanning so a running or freed stack is
     * never scanned concurrently. Both stay 0 in stw mode.
     */
    _Atomic uint32_t gc_epoch;
    _Atomic uint32_t gc_scanning;

    /* task, see co/co_g.c */
    TaskStruct task;

    /* parking, see kl_g_park */
    WaitStruct wait;
} KoalaState;

/* M: one pthread */
typedef struct _ThreadState {
    /* G running on this M, NULL while in the scheduler loop */
    KoalaState *current;
    /* P held by this M, see co/co.h */
    struct _Processor *p;
    /* dedicated scheduler stack: a G leaving its stack (mcall) lands at its top
     * (sched_sp) and the scheduler runs there, isolated from the pthread stack
     */
    void *sched_sp;
    void *sched_stack_lo;
    size_t sched_stack_size;
    /* where the scheduler returns once no G is alive, see co/co_p.c */
    FiberContext *exit_ctx;
    /* index in the M array, 0 is the main pthread */
    int id;
    /* pthread of this M; M 0 records pthread_self of the main pthread */
    pthread_t tid;
} ThreadState;

/* Task type of a G, see vm.c */
extern TypeObject task_type;

/* Current M. Must stay an out-of-line call (see KOALA_NOINLINE_TLS):
 * an inlined TLS read lets the compiler cache the TLS address across a
 * context switch, but a G may resume on another pthread. Do not inline. */
ThreadState *kl_m_current(void);

/* Bind the calling pthread to its M */
void kl_m_set_current(ThreadState *ts);

/* current G */
static inline KoalaState *__ks(void) { return kl_m_current()->current; }

/*
 * CMS GC-thread channel (§5, issue gh-150): claim one frozen G's stack for the
 * GC thread (CAS gc_scanning 0->1). The caller holds sched.lock and has seen
 * gc_epoch lag snap_epoch, but the switch-in channel (gc_stack_scan_switch_in)
 * updates gc_epoch and gc_scanning without that lock: it may have covered this
 * G and let it resume (or finish and recycle its stack) between that test and
 * this CAS. Re-check the epoch after winning the claim -- holding the claim
 * blocks switch-in, so the re-check is stable -- and drop a stale claim instead
 * of handing a rewritten or recycled stack to the scanner. Mirrors the
 * switch-in channel's own double-check. Returns 1 when the claim is held for
 * the caller to scan, 0 otherwise.
 */
static inline int kl_g_claim_try(KoalaState *ks, uint32_t snap_epoch)
{
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&ks->gc_scanning, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return 0;
    }

    if (atomic_load_explicit(&ks->gc_epoch, memory_order_acquire) == snap_epoch) {
        /* the switch-in channel covered this G in the race window */
        atomic_store_explicit(&ks->gc_scanning, 0, memory_order_release);
        return 0;
    }
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_VM_H_ */
