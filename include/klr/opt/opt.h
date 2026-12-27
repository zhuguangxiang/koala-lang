/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_OPT_H_
#define _KOALA_OPT_H_

#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

int type_allowed_to_prop(TypeSpec *ts);

int klr_const_copy_prop_pass(KlrFunc *fn, void *data);

int klr_normalize_pass(KlrFunc *fn, void *data);

int klr_lvn_pass(KlrFunc *fn, void *data);

int klr_remove_only_jump_block(KlrFunc *fn, void *data);
int klr_bb_branch_folding(KlrFunc *fn, void *data);
int klr_remove_unused_block(KlrFunc *fn, void *data);
int klr_merge_block_pass(KlrFunc *fn, void *data);

int klr_dce_pass(KlrFunc *fn, void *data);

void kl_inline(KlrModule *m);
int kl_recursive_self_inline(KlrModule *m);

/* the traditional pipeline: opt rounds + rsi + traditional unroll */
void kl_opt_pipeline(KlrModule *m);

/* Unroll small counted loops, returns the number of unrolled loops. */
int kl_unroll(KlrModule *m);

/*
 * Full unroll (peel) of constant-trip-count loops on the SSA IR, returns the
 * number of unrolled loops. Partial unroll is deferred.
 */
int kl_unroll_ssa(KlrModule *m);

void kl_do_ssa(KlrModule *m);
void kl_exit_ssa(KlrModule *m);

/* the number of instructions replaced */
int kl_do_gvn(KlrModule *m);

/* the number of functions changed */
int kl_do_sccp(KlrModule *m);

/* Loop-invariant code motion, returns the number of hoisted instructions. */
int klr_licm_pass(KlrFunc *fn);

void kl_do_licm(KlrModule *m);

int klr_phi_coalescing_exit_ssa_pass(KlrFunc *fn);

/* de-SSA cleanup: forward let copies, no folding; returns the number of moves forwarded */
int klr_ssa_copy_prop_pass(KlrFunc *fn);

/* the SSA pipeline, mutually exclusive with kl_opt_pipeline */
void kl_ssa_pipeline(KlrModule *m);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_OPT_H_ */
