/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_SCCP_FOLD_H_
#define _KOALA_SCCP_FOLD_H_

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Constant folding and compile-time diagnostics for the SSA SCCP pass. See
 * sccp_fold.c for the run-time semantics a fold reproduces, and the Go-style
 * constant rules a diagnostic enforces. This module is SCCP-only: the
 * traditional -O1 const-copy-prop pass keeps its own folding.
 */

/* Both operands constant: the folded result, or NULL when it must stay. */
KlrValue *klr_fold_binary(int code, TypeSpec *ts, KlrConst *a, KlrConst *b, KlrModule *m);

/* '-', '~' and '!' on a constant, or NULL when it must stay. */
KlrValue *klr_fold_unary(int code, TypeSpec *ts, KlrConst *a, KlrModule *m);

/* A constant cast valid in the destination type, or NULL when it must stay. */
KlrValue *klr_fold_cast(TypeSpec *dst_ts, KlrConst *a, KlrModule *m);

/* A constant tuple read at a constant in-range index: the element, or NULL. */
KlrValue *klr_fold_seq_get(KlrConst *obj, KlrConst *idx);

/* A constant range field read (start / end / step): the bound, or NULL. */
KlrValue *klr_fold_range_field(KlrConst *range, const char *name);

/*
 * Compile-time diagnostics on an instruction whose operands the analysis proved
 * constant: lhs / rhs are the constant operands, NULL when not constant. Reports
 * a Go-style constant error (division by zero, integer overflow, cast overflow or
 * precision loss, shift out of range) via klr_error and sets insn->error; inlined
 * instructions are exempt (their operands may come from arguments, so the run
 * time raises the failure). The forced unwrap of a nil value warns regardless of
 * inlining, but only once. Returns 1 when a new error was reported.
 */
int klr_sccp_diagnose(KlrInsn *insn, KlrConst *lhs, KlrConst *rhs, KlrModule *m);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_SCCP_FOLD_H_ */
