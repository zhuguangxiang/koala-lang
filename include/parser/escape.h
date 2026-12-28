/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_ESCAPE_H_
#define _KOALA_ESCAPE_H_

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * How far the object a value refers to gets away from the frame that created it.
 *
 *   KLR_ESC_NONE   - it stays in the function: only reads and writes of the object itself,
 *                    moves, phis, selects, tuples that do not escape either, and arguments
 *                    of a call whose parameter does not escape either
 *   KLR_ESC_GLOBAL - it is stored into the heap, returned, passed to a callee whose body is
 *                    not visible, or used by an operation that needs its identity
 */
typedef enum _KlrEscape {
    KLR_ESC_NONE = 0,
    KLR_ESC_GLOBAL = 1,
} KlrEscape;

/*
 * Compute the escape verdict of every allocation site (OP_NEW, OP_BUILD_TUPLE) and every
 * parameter of the module, and store it in KlrInsn.escape and KlrParam.escape. Both default to
 * KLR_ESC_GLOBAL, so a value the analysis never proved clean stays conservative. The analysis is
 * read-only: no instruction is changed, so it can run at any point after irgen. It does nothing
 * without --enable-escape, and nothing under -g, where the debugger needs the objects. Use
 * --dump=escape to print the verdicts.
 */
void kl_escape_pass(KlrModule *m);

/*
 * Whether a value of type 'ts' can refer to a heap object. Scalar value types (int, uint, float,
 * bfloat16, bool, enum) are passed by value and can never escape, so they return 0; optional and
 * union types follow their underlying types. Used to give parameters a type-based escape default.
 */
int klr_type_may_ref(TypeSpec *ts);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_ESCAPE_H_ */
