/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Mutex of std/co: a mutual-exclusion lock for tasks. A contended lock() parks
 * the G on the mutex's wait queue (kl_g_park) and frees the M to run other tasks;
 * unlock() wakes the waiters. Waiting never blocks the OS thread, so it is safe
 * on a single M and across co.yield_now(). Non-recursive: a task that already
 * holds it parks forever on a second lock(). Registered by co_native_lib_init.
 */

#include "co/mutex.h"
#include <pthread.h>
#include "common/list.h"
#include "co/co.h"

typedef struct _MutexObject {
    OBJECT_HEAD
    /* guards locked and waiters */
    pthread_mutex_t lock;
    /* Gs parked in lock(), KoalaState.wait.link */
    List waiters;
    /* 0 free, 1 held */
    int locked;
} MutexObject;

// __init__()
static TValue mutex_init(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    MutexObject *mu = SELF_AS(mutex_type);
    pthread_mutex_init(&mu->lock, NULL);
    init_list(&mu->waiters);
    mu->locked = 0;
    return no_value;
}

// lock(): acquire, parking the G (not the M) while another task holds it
static TValue mutex_lock(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    MutexObject *mu = SELF_AS(mutex_type);
    pthread_mutex_lock(&mu->lock);
    while (mu->locked) {
        /* park releases mu->lock once switched away; re-acquire on wake */
        kl_g_park(WAIT_MUTEX, &mu->waiters, &mu->lock);
        pthread_mutex_lock(&mu->lock);
    }
    mu->locked = 1;
    pthread_mutex_unlock(&mu->lock);
    return no_value;
}

// unlock(): release and wake every waiter; one acquires, the rest park again
static TValue mutex_unlock(TValue *self, TValue *args, int nargs)
{
    MutexObject *mu = SELF_AS(mutex_type);
    pthread_mutex_lock(&mu->lock);
    mu->locked = 0;
    kl_g_unpark_all(&mu->waiters);
    pthread_mutex_unlock(&mu->lock);
    return no_value;
}

// try_lock() bool: acquire only if free; never parks
static TValue mutex_try_lock(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    MutexObject *mu = SELF_AS(mutex_type);
    pthread_mutex_lock(&mu->lock);
    int got = !mu->locked;
    if (got) mu->locked = 1;
    pthread_mutex_unlock(&mu->lock);
    return bool_value(got);
}

static void mutex_free(Object *obj)
{
    MutexObject *mu = (MutexObject *)obj;
    pthread_mutex_destroy(&mu->lock);
}

static MethodDef mutex_methods[] = {
    { "__init__", mutex_init },
    { "lock", mutex_lock },
    { "unlock", mutex_unlock },
    { "try_lock", mutex_try_lock },
    { "__enter__", mutex_lock },
    { "__exit__", mutex_unlock },
    { NULL },
};

/* pub class Mutex : Withable { ... } */
TypeObject mutex_type = {
    ._type = &type_type,
    .name = "Mutex",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(MutexObject),
    ._free = mutex_free,
    .methdefs = mutex_methods,
};
