/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_FOLD_H_
#define _KOALA_FOLD_H_

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Constant folding with the semantics of the run time, shared by the folding
 * passes (SCCP, const-copy-prop, simplify). See fold.c for what a fold must
 * reproduce and when it must leave the operation alone.
 */

/* Both operands constant: the folded result, or NULL when it must stay. */
KlrValue *klr_fold_binary(int code, TypeSpec *ts, KlrConst *a, KlrConst *b, KlrModule *m);

/* '-', '~' and '!' on a constant, or NULL when it must stay. */
KlrValue *klr_fold_unary(int code, TypeSpec *ts, KlrConst *a, KlrModule *m);

/* A cast between integer types in the range of the destination, or NULL. */
KlrValue *klr_fold_cast(TypeSpec *dst_ts, KlrConst *a, KlrModule *m);

/* A constant tuple read at a constant in-range index: the element, or NULL. */
KlrValue *klr_fold_seq_get(KlrConst *obj, KlrConst *idx);

/* A constant range field read (start / end / step): the bound, or NULL. */
KlrValue *klr_fold_range_field(KlrConst *range, const char *name);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_FOLD_H_ */
