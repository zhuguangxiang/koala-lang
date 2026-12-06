/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * The koala `std/co` module: spawn, yield_now and current over the M-P-G
 * scheduler (runtime/proc.c). A Task is the G itself (task_type, vm.c);
 * its methods get, cancel and state are registered here. Mutex lives in
 * mutex.c (mutex_type).
 */

#include "co/mutex.h"
#include "excobj.h"
#include "proc.h"
#include "tupleobj.h"

#ifdef __cplusplus
extern "C" {
#endif

/* enum State of __co__.kl, an int64, same order */
#define STATE_RUNNING   0
#define STATE_DONE      1
#define STATE_CANCELLED 2

/* get() T?: the result once the task ended; nil when it has none or was
 * cancelled, without waiting for it. Never raises
 */
static TValue task_get(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    KoalaState *t = SELF_AS(task_type);

    /* waiting for itself would never end */
    if (t == __ks()) return nil_value;

    /* woken when it ends or is cancelled */
    kl_wait_done(t);

    if (kl_ks_cancelled(t)) return nil_value;
    return t->task.result;
}

/* cancel() bool: only sets the flag, the task decides whether to stop */
static TValue task_cancel(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    return bool_value(kl_cancel_ks(SELF_AS(task_type)));
}

/* state() State: a cancel request wins over the end */
static TValue task_state(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    KoalaState *t = SELF_AS(task_type);
    if (kl_ks_cancelled(t)) return int64_value(STATE_CANCELLED);
    if (kl_ks_dead(t)) return int64_value(STATE_DONE);
    return int64_value(STATE_RUNNING);
}

static MethodDef task_methods[] = {
    { "get", task_get },
    { "cancel", task_cancel },
    { "state", task_state },
    { NULL },
};

/* spawn(fn any, args ...any) Task: the varargs arrive as a tuple, or absent */
static TValue co_spawn(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1 || nargs == 2);
    Object *fn = NULL;
    if (is_ref(&args[0])) fn = to_obj(&args[0]);
    /* a koala function, or a native one */
    if (!fn || (!IS_CODE(fn) && !IS_CFUNC(fn))) {
        raise_exc_str("spawn expects a function");
        return error_value;
    }
    TValue *argv = NULL;
    int n = 0;
    if (nargs == 2 && !is_nil(&args[1])) {
        Object *tup = to_obj(&args[1]);
        ASSERT(IS_TUPLE(tup));
        n = (int)TUPLE_SIZE(tup);
        argv = TUPLE_ITEMS(tup);
    }
    /* the args are copied by kl_spawn */
    return obj_value(kl_spawn(fn, argv, n));
}

/* yield_now() */
static TValue co_yield_now(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    kl_yield();
    return no_value;
}

/* current() Task */
static TValue co_current(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    return obj_value(__ks());
}

void co_native_lib_init(NativeLib *lib)
{
    /* task_type is the G's type (vm.c); its koala methods live here */
    task_type.methdefs = task_methods;
    kl_reg_type(lib, &task_type);
    kl_reg_type(lib, &mutex_type);
    kl_reg_func(lib, "spawn", co_spawn);
    kl_reg_func(lib, "yield_now", co_yield_now);
    kl_reg_func(lib, "current", co_current);
}

#ifdef __cplusplus
}
#endif
