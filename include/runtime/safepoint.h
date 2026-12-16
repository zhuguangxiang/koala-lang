/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_SAFEPOINT_H_
#define _KOALA_SAFEPOINT_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Safepoints: where a thread running koala code may stop for a stop-the-world
 * pause of the GC. A poll reads a byte of the poll page; the GC protects the
 * page and the fault stops the thread until the GC ends (gc.c).
 */

/* the poll page, also read by JIT code */
extern uint8_t kl_poll_page[4096];

/* volatile alone orders only volatile accesses: plain heap accesses could be
 * moved across the poll by the compiler, i.e. across a STW the fault starts.
 * Signal fences (compiler-only, no CPU fence) pin them on their side; the
 * fault handler is a signal handler of this thread (issue 160). The GCC
 * builtin works in C and C++ alike. */
static inline void kl_safepoint_poll(void)
{
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    (void)*(volatile uint8_t *)kl_poll_page;
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

/* Count the calling thread as stopped while it blocks outside a safepoint,
 * e.g. in a system call: the GC runs without waiting for it. No koala object
 * may be touched or allocated in between; buffers are taken before entering.
 * kl_leave_safepoint waits while the GC holds the stop gate closed, polls,
 * and keeps errno.
 *
 * Pairing contract (the stop-gate proof relies on it, docs 10A.2): each P
 * is in the stop set at most once at a time -- no nested enter on one P;
 * every enter is matched by exactly one leave. A stop registration may be
 * handed over only when its thread is gone (joined): the joiner then
 * leaves on its behalf (kl_m_stop) or adopts the P. Never call
 * kl_leave_safepoint while holding a lock the GC takes inside a STW.
 */
void kl_enter_safepoint(void);
void kl_leave_safepoint(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_SAFEPOINT_H_ */
