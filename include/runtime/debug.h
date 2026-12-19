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

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_DEBUG_H_ */