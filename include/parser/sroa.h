/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_SROA_H_
#define _KOALA_SROA_H_

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Scalar replacement of aggregates: an allocation site (OP_NEW) that kl_escape_pass proved
 * KLR_ESC_NONE, whose object only moves into one immutable local slot and is only accessed
 * through constant scalar fields (int / float / bool), is split into one local slot per
 * accessed field. The allocation, the empty __init__ call, the slot and the field accesses
 * are erased; field reads become reads of the field slot, field writes become moves.
 *
 * Runs after kl_escape_pass, only with --enable-escape, never under -g. Returns 1 if any
 * site was replaced.
 */
int kl_sroa_pass(KlrModule *m);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_SROA_H_ */
