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

static inline void kl_safepoint_poll(void) { (void)*(volatile uint8_t *)kl_poll_page; }

/* Count the calling thread as stopped while it blocks outside a safepoint,
 * e.g. in a system call: the GC runs without waiting for it. No koala object
 * may be touched or allocated in between; buffers are taken before entering.
 * kl_leave_safepoint polls, so the thread stops there if a GC is still
 * running, and keeps errno.
 */
void kl_enter_safepoint(void);
void kl_leave_safepoint(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_SAFEPOINT_H_ */
