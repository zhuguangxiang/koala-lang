/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 *
 * x86-64 System V part of the fiber primitives: the initial frame that
 * kl_g_ctx_switch (co_ctx_x86_64.S) resumes into.
 */

#include <stddef.h>
#include <stdint.h>
#include "common.h"
#include "co/co_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* default MXCSR: all SSE exceptions masked, round to nearest */
#define FIBER_DEFAULT_MXCSR 0x1F80
/* default x87 control word: all exceptions masked, 64-bit precision */
#define FIBER_DEFAULT_X87_CW 0x037F

/*
 * Saved frame of a suspended fiber, from low to high address, in the order
 * kl_g_ctx_switch (co_ctx_x86_64.S) pops it: MXCSR and x87 CW (the `sub $8`
 * slot), r15, r14, r13, r12, rbx, rbp, then the return address.
 */
typedef struct _FiberFrame {
    uint32_t mxcsr;
    uint16_t x87_cw;
    uint16_t unused;
    void *r15;
    void *r14;
    /* argument of the entry function, read by kl_g_ctx_trampoline */
    void *r13;
    /* entry function, called by kl_g_ctx_trampoline */
    void *r12;
    void *rbx;
    void *rbp;
    /* where `ret` in kl_g_ctx_switch jumps */
    void (*ret)(void);
    /* keeps rsp == 8 (mod 16) after `ret`, as right after a `call` */
    void *align;
} FiberFrame;

_Static_assert(sizeof(FiberFrame) % 16 == 8, "FiberFrame must keep post-call alignment");
_Static_assert(offsetof(FiberFrame, ret) + sizeof(void *) + sizeof(void *) == sizeof(FiberFrame),
               "return address must sit right below the alignment slot");

void kl_g_ctx_init(FiberContext *ctx, void *top, void (*fn)(void *), void *arg)
{
    /* frame that kl_g_ctx_switch "returns" into: it pops the callee-saved
     * registers, then `ret` enters kl_g_ctx_trampoline, which calls fn(arg) */
    ASSERT(((uintptr_t)top & 15) == 0);
    FiberFrame *frame = (FiberFrame *)top - 1;
    *frame = (FiberFrame){
        .mxcsr = FIBER_DEFAULT_MXCSR,
        .x87_cw = FIBER_DEFAULT_X87_CW,
        .r13 = arg,
        .r12 = (void *)fn,
        .ret = kl_g_ctx_trampoline,
    };
    ctx->stack_pointer = frame;
}

#ifdef __cplusplus
}
#endif
