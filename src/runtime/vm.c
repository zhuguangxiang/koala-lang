/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* pthread_getattr_np */
#endif
#include "vm.h"
#include <pthread.h>
#include "args.h"
#include "atom.h"
#include "bytesobj.h"
#include "co/co.h"
#include "debug.h"
#include "excobj.h"
#include "gc.h"
#include "gcmodule.h"
#include "jit/jit.h"
#include "koala.h"
#include "log.h"
#include "modobj.h"

#ifdef __cplusplus
extern "C" {
#endif

/* pthread */
static thread_local ThreadState *__ts;

/* out of line on purpose: see KOALA_NOINLINE_TLS and vm.h; an inlined TLS
 * read may have its address cached across a context switch, but a G may
 * resume on another pthread */
KOALA_NOINLINE_TLS ThreadState *kl_m_current(void) { return __ts; }

KOALA_NOINLINE_TLS void kl_m_set_current(ThreadState *ts) { __ts = ts; }

/* Mark what a G refers to; its stack until it is released */
static void kl_g_mark(Object *obj)
{
    KoalaState *ks = (KoalaState *)obj;
    /* ks->exc is mm-allocated, not a GC block */
    /*
     * §5/B1-R: result/group outlive finish and are never freed, so mark them
     * in every phase: a finished G leaves sched.all, and a later cycle reaches
     * its ks only through the Task object's gray scan.
     * §5/B1: fn/args/nargs and the stack are scanned only with the world
     * stopped (stw FULL, cms STW-1/Remark/FULL): release_exec frees args
     * concurrently during CO_MARK; the stack goes through the gc_epoch claim
     * + dual channel there.
     */
    gc_g_mark_stable(ks);
    if (!gc_is_co_mark()) {
        gc_g_mark_meta(ks);
        if (ks->stack_base) gc_mark_stack(ks);
    }
}

/* Release what a collected G still holds; the GC frees the object itself */
static void kl_g_free(Object *obj)
{
    KoalaState *ks = (KoalaState *)obj;
    /* unfinished and dead G are GC roots: only released G are collected */
    ASSERT(!ks->task.region);
    list_remove(&ks->task.group_link);
    kl_free_exc(ks->exc);
    ks->exc = NULL;

    /* drop any pending debugger step request of this G */
    kl_debug_g_free(ks);
}

/* pub class Task: a G seen by Koala code */
TypeObject task_type = {
    ._type = &type_type,
    .name = "Task",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(KoalaState),
    ._mark = kl_g_mark,
    ._free = kl_g_free,
};

/* number of P and M, KOALA_THREADS */
static int nthreads;

/* what the first G runs */
static struct {
    char *path;
    char *verb;
    int (*body)(Object *m);
    int status;
} first;

/* Entry of the first G, a G like any other: load the modules, run body */
static TValue first_main(TValue *self, TValue *args, int nargs)
{
    (void)self;
    (void)args;
    (void)nargs;
    kl_load_module("std/builtin");
    Object *m = kl_load_module(first.path);
    if (!m) {
        fprintf(stderr, "koala: failed to load module '%s'\n", first.path);
        first.status = -1;
        return nil_value;
    }
    if (kl_has_load_error()) {
        fprintf(stderr, "koala: cannot %s '%s': native library failed to load\n", first.verb,
                first.path);
        first.status = -1;
        return nil_value;
    }
    first.status = first.body(m);
    return nil_value;
}

int kl_run_first_g(char *path, char *verb, int (*body)(Object *m))
{
    first.path = path;
    first.verb = verb;
    first.body = body;
    first.status = 0;
    kl_g_spawn_main(kl_new_cfunc("main", first_main, NULL), NULL, 0);
    /* after the first G: a worker with no G alive would leave at once */
    kl_m_start(nthreads);
    /* every mutator is up: open the GC trigger gate (cms startup window) */
    gc_ready();
    kl_p_schedule();
    return first.status;
}

/*
 * main(): an uncaught exception ends this G only, printed. The exit status
 * names the failure class (issue-8 / issue-60): an uncaught error in any
 * module's top-level code (__init__) gives KL_EXIT_INIT_ERROR, one in main()
 * gives KL_EXIT_MAIN_ERROR; init outranks main.
 */
static int run_main(Object *_m)
{
    ModuleObject *m = (ModuleObject *)_m;
    int main_failed = 0;

    if (m->main) {
        /*
         * kldb v2 (gh-141): load the Koala command loop before main's first
         * instruction; its module init registers on_stop with the debugger.
         * Missing package: warn once and keep the v1 C loop as the fallback.
         */
        if (kl_debug_on && !kl_load_module("koala/kldb")) {
            fprintf(stderr, "koala: warning: koala/kldb not found, using the built-in debug loop\n");
        }

        TValue val = kl_call_code(m->main, NULL, 0);
        if (is_error(&val)) {
            Object *exc = pop_exc();
            flockfile(stdout);
            print_exc_and_free(exc);
            funlockfile(stdout);
            main_failed = 1;
        }
    }

    if (kl_has_init_error()) return KL_EXIT_INIT_ERROR;
    if (main_failed) return KL_EXIT_MAIN_ERROR;
    return 0;
}

int koala_run_file(char *path) { return kl_run_first_g(path, "run", run_main); }

/* n M and P; the main pthread is M 0 (co_m.c), an M like the others; the
 * workers start with the first G (kl_run_first_g)
 */
static void init_threads(int n)
{
    nthreads = n;
    kl_p_init(n);
    kl_m_init();
}

/* KOALA_THREADS: number of P, 1 by default */
static int nthreads_config(void)
{
    const char *s = getenv("KOALA_THREADS");
    int n = s ? atoi(s) : 1;
    if (n < 1 || n > KL_MAX_PROCS) panic("koala: KOALA_THREADS=%s, must be 1..%d", s, KL_MAX_PROCS);
    return n;
}

void koala_initialize(void)
{
    /* init logger */

    /* no-op with NOLOG (debug/release); level by KOALA_LOG_LEVEL */
    init_log("koala", LOG_TRACE, NULL, 0);

    /* init atom string table */
    init_atom();

    /* init garbage collector */
    gc_init();
    gc_debug_init();

    /* init global module table */
    kl_init_module_stbl();

    /* init global mock registry (consulted only in test mode) */
    kl_init_mock_stbl();

    /* the main pthread is M 0 */
    init_threads(nthreads_config());

    /* shared objects, before any other M can ask for them */
    kl_init_empty_str();
    kl_init_empty_bytes();
}

/* Fast exit skips the per-object heap teardown at exit; the OS reclaims the
 * memory. Off by default. --fast-exit only enables; otherwise
 * KOALA_FAST_EXIT=1/0 decides.
 */
static int kl_fast_exit_enabled(void)
{
    if (kl_get_cmd_opt()->fast_exit) return 1;
    const char *s = getenv("KOALA_FAST_EXIT");
    if (s) {
        if (strcmp(s, "1") == 0) return 1;
        if (strcmp(s, "0") == 0) return 0;
    }
    return 0;
}

void koala_finalize(void)
{
    /*
     * GC at rest before ANY teardown (§3.1 exit window): static type cleanup,
     * G release and the stop-count rebalance in kl_m_stop must never overlap a
     * cycle. Quiescing after kl_fini_static_types left the marker reading type
     * metadata this thread had already freed (asan heap-use-after-free in
     * gc_mark_value <- instance_mark); quiescing only before kl_m_stop fixed
     * the gh-151 exit hang but not that window. Shared by normal and fast exit.
     */
    gc_quiesce();

    /* print jit stats before gc_fini closes the std streams */
    kl_jit_fini();

    /* clean static types before gc_fini frees the dynamic ones */
    kl_fini_static_types();

    /* no G is alive: join the workers, release what the dead G held */
    kl_m_stop();
    kl_p_abandon();

    if (kl_fast_exit_enabled()) {
        /* Fast exit: stop the GC thread, then leave the whole heap to the
         * OS instead of walking every object (_free hooks included). No
         * _free hook flushes output; C stdio is flushed when main returns.
         * Open fds are closed by the kernel, orphan children by init.
         */
        gc_fini_fast();
        kl_m_fini();
        fini_log();
        return;
    }

    /* finalize garbage collector */
    gc_fini();

    /* entries only hold module pointers, safe after gc_fini */
    kl_fini_module_stbl();

    /* finalize global mock registry */
    kl_fini_mock_stbl();

    kl_p_destroy();

    kl_m_fini();

    /* finalize atom string table */
    fini_atom();

    /* finalize logger */
    fini_log();
}

#ifdef __cplusplus
}
#endif
