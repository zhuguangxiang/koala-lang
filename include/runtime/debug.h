/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_DEBUG_H_
#define _KOALA_DEBUG_H_

#include "vm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Global switch of the built-in debugger (koala --debug). 0 in the normal
 * profile: the dispatch hook costs one highly predictable branch.
 */
extern int kl_debug_on;

/* Called at every instruction boundary when kl_debug_on is set.
 * cf->pc holds the current instruction (the dispatch hook sets it).
 */
void kl_debug_at_insn(KoalaState *ks, CallFrame *cf);

/* Notify the debugger that a G was collected (called from the G's GC free
 * hook). Never blocks on the debugger lock: the pointer is queued under a
 * short mutex and its step request is pruned by the next dispatch hook.
 * No-op when the debugger is off.
 */
void kl_debug_g_free(KoalaState *ks);

/*---------------------------------------------------------------------------+
 |   kldb v2 (docs/koala_debug.md §10, gh-141): Koala command loop            |
 |                                                                           |
 |   The Koala package koala/kldb registers an on_stop callback; at a stop   |
 |   the hook hands control to it instead of the v1 C loop (which stays as   |
 |   the fallback when no callback is registered). The callback drives the   |
 |   prompt through the kl_dbg_* primitives below and returns an action      |
 |   code. All primitives are valid only while the callback runs.            |
 +---------------------------------------------------------------------------*/

/* action codes returned by the on_stop callback */
enum {
    KL_DBG_CONTINUE = 0, /* c: run to the next stop */
    KL_DBG_STEP = 1,     /* s: step into */
    KL_DBG_NEXT = 2,     /* n: step over */
    KL_DBG_FINISH = 3,   /* finish: run until the frame returns */
    KL_DBG_QUIT = 4,     /* q: exit the process */
};

/* Register the on_stop callback (a koala func value taking no arguments and
 * returning an action code). The value is rooted for the process lifetime.
 * Called once from the kldb package at load time.
 */
KOALA_EXPORT void kl_dbg_register(TValue *fn);

/* Native-lib init of the koala/kldb package: its 'link "koala"' resolves
 * this symbol in the koala executable, binding the @native primitives to
 * the kl_dbg_* functions above (no shim library is needed).
 */
KOALA_EXPORT void kldb_native_lib_init(NativeLib *lib);

/* Number of frames of the stopped G; frame 0 is the stopped frame. */
KOALA_EXPORT int kl_dbg_frame_count(void);

/* Print "> func() file:line" and the source line of frame fi (v1 format). */
KOALA_EXPORT void kl_dbg_location(int fi);

/* Print the koala backtrace of the stopped G (v1 'bt' format). */
KOALA_EXPORT void kl_dbg_backtrace(void);

/* List the source around frame fi's line (v1 'l'). */
KOALA_EXPORT void kl_dbg_list(int fi);

/* Evaluate and print an expression in frame fi (v1 'p'). */
KOALA_EXPORT void kl_dbg_print(int fi, const char *expr);

/* Set/list breakpoints, arg as in v1 'b' ("" lists); fi is the frame whose
 * module/file context the argument resolves against.
 */
KOALA_EXPORT void kl_dbg_break(int fi, const char *arg);

/* Delete breakpoint n (v1 'd <n>'). */
KOALA_EXPORT void kl_dbg_delete(const char *arg);

/* Delete all breakpoints (v1 'cl'). */
KOALA_EXPORT void kl_dbg_clear(void);

/* Set a temporary breakpoint (v2 'tbreak'), removed after its first hit. */
KOALA_EXPORT void kl_dbg_tbreak(int fi, const char *arg);

/* Enable/disable breakpoint n, or all when arg is "" (v2 'enable'/'disable'). */
KOALA_EXPORT void kl_dbg_enable(const char *arg);
KOALA_EXPORT void kl_dbg_disable(const char *arg);

/* Skip the next count hits of breakpoint n (v2 'ignore <n> <count>'). */
KOALA_EXPORT void kl_dbg_ignore(const char *arg);

/* List breakpoints with state (v2 'info break'). */
KOALA_EXPORT void kl_dbg_info_break(void);

/* Print the named locals / args of frame fi (v2 'info locals' / 'info args'). */
KOALA_EXPORT void kl_dbg_info_locals(int fi);
KOALA_EXPORT void kl_dbg_info_args(int fi);

/* Describe the selected frame fi (v2 'info frame'). */
KOALA_EXPORT void kl_dbg_info_frame(int fi);

/* List source per 'l [spec]' (bare / <n> / <file>:<n>) against frame fi. */
KOALA_EXPORT void kl_dbg_list_arg(int fi, const char *arg);

/* The named locals of frame fi as a list[str] (for Tab completion, step 5e). */
KOALA_EXPORT Object *kl_dbg_locals(int fi);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_DEBUG_H_ */