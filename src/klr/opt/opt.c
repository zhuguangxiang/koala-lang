/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "opt.h"
#include <stdio.h>
#include "cmd.h"
#include "pass.h"

#ifdef __cplusplus
extern "C" {
#endif

/* const-copy-prop */
static KlrPass const_copy_prop_pass = {
    .name = "const-copy-prop",
    .run = klr_const_copy_prop_pass,
};

/* normalize */
static KlrPass normalize_pass = {
    .name = "normalize",
    .run = klr_normalize_pass,
};

/* lvn */
static KlrPass lvn_pass = {
    .name = "lvn",
    .run = klr_lvn_pass,
};

/* cfg-bb-opt */
static KlrPass cfg_remove_only_jump_pass = {
    .name = "cfg-remove-only-jump",
    .run = klr_remove_only_jump_block,
};

static KlrPass cfg_branch_folding_pass = {
    .name = "cfg-branch-folding",
    .run = klr_bb_branch_folding,
};

static KlrPass cfg_remove_unused_pass = {
    .name = "cfg-remove-unused",
    .run = klr_remove_unused_block,
};

static KlrPass cfg_merge_block_pass = {
    .name = "cfg-merge-block",
    .run = klr_merge_block_pass,
};

/* dce */
static KlrPass dce_pass = {
    .name = "dead-code-elimination",
    .run = klr_dce_pass,
};

/* one round of the traditional passes, re-run after rsi and each unroll */
static void kl_optimize(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    int dump = dump_ir_enabled();

    KlrPassManager pm;
    pm_init(&pm, "opt_pass");

    // const_copy_prop_pass
    pm_add_pass(&pm, &const_copy_prop_pass, dump);

    // normalize_pass
    pm_add_pass(&pm, &normalize_pass, dump);

    // local value numbering (lvn) pass
    pm_add_pass(&pm, &lvn_pass, dump);

    // cfg_bb_opt_pass
    KlrPassManager cfg_bb_opt_pm;
    pm_init(&cfg_bb_opt_pm, "cfg_bb_opt_pass");

    pm_add_pass(&cfg_bb_opt_pm, &cfg_remove_only_jump_pass, 0);
    pm_add_pass(&cfg_bb_opt_pm, &cfg_branch_folding_pass, 0);
    pm_add_pass(&cfg_bb_opt_pm, &cfg_remove_unused_pass, 0);
    pm_add_pass(&cfg_bb_opt_pm, &cfg_merge_block_pass, 0);

    pm_add_pm_as_pass(&pm, &cfg_bb_opt_pm, dump);

    // dce_pass
    pm_add_pass(&pm, &dce_pass, dump);

    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        pm.run(fn, &pm);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            pm.run(fn, &pm);
        }
    }

    pm_fini(&cfg_bb_opt_pm);
    pm_fini(&pm);
}

/*
 * The traditional (non-SSA) pipeline: one opt round, then recursive
 * self-inlining and counted-loop unrolling, each followed by another
 * opt round. With --ssa, kl_ssa_pipeline runs instead: rsi is ignored
 * and the unrolling runs on the SSA IR.
 */
void kl_opt_pipeline(KlrModule *m)
{
    kl_optimize(m);

    if (rsi_enabled()) {
        if (kl_recursive_self_inline(m)) {
            kl_optimize(m);
        }
    }

    if (unroll_enabled()) {
        if (!domtree_enabled()) {
            fprintf(stderr, "warning: --unroll needs --domtree, ignored\n");
        } else {
            for (int round = 0; round < 4 && kl_unroll(m); round++) kl_optimize(m);
        }
    }
}

static void run_pipeline(KlrPassManager *pm, KlrModule *m)
{
    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        pm->run(fn, pm);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            pm->run(fn, pm);
        }
    }
}

/*
 * SCCP and GVN to a fixed point: the constants SCCP folds and the blocks
 * it removes bring equal expressions to GVN, and a merge of GVN brings a
 * constant to SCCP, a phi or a comparison of two values it made one. Each
 * pass ends with the CFG cleanups and DCE. A round changing nothing ends
 * the loop; the cap guards against the two undoing each other.
 */
static void sccp_gvn_fixpoint(KlrModule *m)
{
    for (int round = 0; round < 4; round++) {
        int changed = kl_do_sccp(m);
        kl_verify(m, "sccp");
        /* a compile-time diagnostic (SCCP) stops the fixpoint */
        if (m->errors > 0) break;
        changed += kl_do_gvn(m);
        kl_verify(m, "gvn");
        if (!changed) break;
    }
}

/* the IR after the unroll stage (peel + re-fold), one header per function */
static void dump_unroll_ir(KlrModule *m)
{
    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        fprintf(stdout, "--- IR Dump After unroll [@%s] ---\n", fn->name);
        klr_print_func(fn, stdout);
    }
    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        func_foreach(fn, kls) {
            if (!fn) continue;
            fprintf(stdout, "--- IR Dump After unroll [@%s::%s] ---\n", kls->name, fn->name);
            klr_print_func(fn, stdout);
        }
    }
}

void kl_ssa_pipeline(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    int dump = dump_ir_enabled();

    KlrPassManager pm;
    pm_init(&pm, "ssa_opt_pass");

    // normalize_pass
    pm_add_pass(&pm, &normalize_pass, dump);

    // 1. cfg_bb_opt_pass
    KlrPassManager cfg_bb_opt_pm;
    pm_init(&cfg_bb_opt_pm, "cfg_bb_ssa_opt_pass");

    pm_add_pass(&cfg_bb_opt_pm, &cfg_remove_only_jump_pass, 0);
    pm_add_pass(&cfg_bb_opt_pm, &cfg_remove_unused_pass, 0);
    pm_add_pass(&cfg_bb_opt_pm, &cfg_merge_block_pass, 0);

    pm_add_pm_as_pass(&pm, &cfg_bb_opt_pm, dump);

    // 2. dce_pass
    pm_add_pass(&pm, &dce_pass, dump);

    run_pipeline(&pm, m);

    kl_verify(m, "ssa-opt before ssa");

    kl_do_ssa(m);
    kl_verify(m, "ssa");

    /*
     * fold constants and range-loop selects first, so unroll recognizes the
     * simplified exit tests
     */
    sccp_gvn_fixpoint(m);

    /* a compile-time diagnostic (SCCP) stops the pipeline after the fixpoint */
    if (m->errors > 0) {
        pm_fini(&cfg_bb_opt_pm);
        pm_fini(&pm);
        return;
    }

    kl_do_licm(m);
    kl_verify(m, "licm");

    /*
     * peel small constant-trip-count loops, then re-fold: the copies' counters
     * become constants and the now unreachable original loop is removed
     */
    if (unroll_enabled()) {
        kl_unroll_ssa(m);
        kl_verify(m, "unroll");
        sccp_gvn_fixpoint(m);
        if (m->errors > 0) {
            pm_fini(&cfg_bb_opt_pm);
            pm_fini(&pm);
            return;
        }
        if (dump_ssa_enabled()) dump_unroll_ir(m);
    }

    kl_exit_ssa(m);

    run_pipeline(&pm, m);

    kl_verify(m, "ssa-opt exit");

    pm_fini(&cfg_bb_opt_pm);
    pm_fini(&pm);
}

#ifdef __cplusplus
}
#endif
