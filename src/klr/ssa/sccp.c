/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Sparse Conditional Constant Propagation (SCCP) for Koala SSA IR.
 *
 * Lattice (three-level, per SSA value):
 *   TOP    - undefined / not yet determined (initial state)
 *   CONST  - known constant value
 *   BOTTOM - overdefined / variable (non-constant)
 *
 * Meet rules (monotone, descending only):
 *   meet(TOP, x)    = x
 *   meet(BOTTOM, x) = BOTTOM
 *   meet(c, c)      = c          (same constant)
 *   meet(c1, c2)    = BOTTOM     (different constants)
 *
 * Two worklists drive the analysis:
 *   CFG worklist - edges (KlrEdge) to process for reachability
 *   SSA worklist - values (KlrValue) whose lattice descended
 *
 */

#include <stdint.h>
#include "cmd.h"
#include "log.h"
#include "mm.h"
#include "opt.h"
#include "queue.h"
#include "sccp_fold.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------ Lattice Value ------ */
typedef enum _LatticeKind {
    LATTICE_TOP,   // ⊤: no value known yet
    LATTICE_CONST, // constant value
    LATTICE_BOTTOM // ⊥: non-constant / overdefined
} LatticeKind;

static char *lv_str[] = {
    "TOP",
    "CONST",
    "BOTTOM",
};

typedef struct _LatticeValue {
    LatticeKind kind;
    /* valid only when kind == LAT_CONST */
    KlrValue *val;
} LatticeValue;

static inline LatticeValue lv_top(void) { return (LatticeValue){ LATTICE_TOP, NULL }; }
static inline LatticeValue lv_const(KlrValue *v) { return (LatticeValue){ LATTICE_CONST, v }; }
static inline LatticeValue lv_bottom(void) { return (LatticeValue){ LATTICE_BOTTOM, NULL }; }

/* Lattice meet operation.
 * Direction of information flow: TOP (Unknown) -> CONST -> BOTTOM (Conflict)
 */
static LatticeValue lv_meet(LatticeValue a, LatticeValue b)
{
    /* 1. TOP is the identity element: meet(TOP, x) = x */
    if (a.kind == LATTICE_TOP) return b;
    if (b.kind == LATTICE_TOP) return a;

    /* 2. BOTTOM is the annihilator: meet(BOTTOM, x) = BOTTOM */
    if (a.kind == LATTICE_BOTTOM || b.kind == LATTICE_BOTTOM) {
        return lv_bottom();
    }

    /* 3. Both are CONST: agree -> keep constant, disagree -> conflict (BOTTOM) */
    if (a.val == b.val) {
        return a;
    }

    return lv_bottom();
}

/* Check if two lattice values are equal. */
static bool lv_equal(LatticeValue a, LatticeValue b)
{
    if (a.kind != b.kind) return false;
    if (a.kind == LATTICE_CONST) return a.val == b.val;
    return true; /* TOP == TOP, BOTTOM == BOTTOM */
}

/* Lattice map entry: KlrValue -> LatticeValue */
typedef struct {
    HashMapEntry hnode;
    KlrValue *key;
    LatticeValue lv;
} LatticeEntry;

typedef struct _SCCPContext {
    KlrFunc *fn;
    /* KlrValue -> LatticeEntry */
    HashMap lattice;
    /* edges to process */
    Queue cfg_wklist;
    /* values to re-evaluate */
    Queue ssa_wklist;
} SCCPContext;

/** Get lattice value; returns TOP if no entry exists. */
LatticeValue get_lattice(SCCPContext *ctx, KlrValue *val)
{
    /* value is constant, no need for map lookup */
    if (klr_is_const(val)) return lv_const(val);

    /* a function/class symbol is a fixed, never-nil value, like a parameter.
     * It must not fall through to TOP: meet(TOP, nil) = nil would fold a
     * phi(func, nil) to nil. Not lv_const either: fold_binary would read it
     * as a KlrConst. */
    if (klr_is_sym_const(val)) return lv_bottom();

    /* value is parameter, no need for map lookup */
    if (klr_is_param(val)) return lv_bottom();

    LatticeEntry key = { .key = val };
    hashmap_entry_init(&key, mem_hash(&val, sizeof(void *)));
    LatticeEntry *e = hashmap_get(&ctx->lattice, &key);
    return e ? e->lv : lv_top();
}

static bool set_lattice(SCCPContext *ctx, KlrValue *val, LatticeValue lv)
{
    if (lv.kind == LATTICE_TOP) {
        log_info("set_lattice: %s -> TOP, no need to set", klr_value_name(val));
        return false;
    }

    if (klr_is_const(val)) {
        log_info("set_lattice: %s is constant, no need to set", klr_value_name(val));
        return false;
    }

    if (klr_is_param(val)) {
        log_info("set_lattice: %s is parameter, no need to set", klr_value_name(val));
        return false;
    }

    LatticeEntry key = { .key = val };
    hashmap_entry_init(&key, mem_hash(&val, sizeof(void *)));
    LatticeEntry *e = hashmap_get(&ctx->lattice, &key);
    if (e) {
        log_info("set_lattice: %s current lattice %s, new lattice %s", klr_value_name(val),
                 lv_str[e->lv.kind], lv_str[lv.kind]);
        LatticeValue merged = lv_meet(e->lv, lv);
        if (lv_equal(e->lv, merged)) {
            log_info("set_lattice: %s lattice %s is not changed", klr_value_name(val),
                     lv_str[lv.kind]);
            return false;
        }
        log_info("set_lattice: %s lattice %s -> %s", klr_value_name(val), lv_str[e->lv.kind],
                 lv_str[merged.kind]);
        e->lv = merged;
        return true;
    }

    e = mm_alloc_obj(e);
    hashmap_entry_init(e, mem_hash(&val, sizeof(void *)));
    e->key = val;
    e->lv = lv;
    hashmap_put_only(&ctx->lattice, e);
    log_info("set_lattice: %s lattice %s -> %s", klr_value_name(val), lv_str[LATTICE_TOP],
             lv_str[lv.kind]);
    return true;
}

/*
 * Both operands being constants, the operation is folded with the semantics
 * of the run time; one it cannot fold, as a division by zero, is left where
 * it is
 */
static LatticeValue fold_binary(SCCPContext *ctx, KlrInsn *insn, LatticeValue lv, LatticeValue rv)
{
    if (lv.kind != LATTICE_CONST || rv.kind != LATTICE_CONST) return lv_bottom();

    KlrValue *out = klr_fold_binary(insn->code, insn->ts, (KlrConst *)lv.val, (KlrConst *)rv.val,
                                    ctx->fn->module);
    return out ? lv_const(out) : lv_bottom();
}

/*
 * A class literal used as a value: an immutable type-object singleton, compared
 * by identity (irgen resolves every reference of a class to the same pointer).
 */
static int is_class_symbol(KlrValue *val)
{
    return val->kind == KLR_VALUE_KLASS || val->kind == KLR_VALUE_EXT_KLASS;
}

static LatticeValue eval_insn(SCCPContext *ctx, KlrInsn *insn)
{
    /* ---- Phi: meet of operands from executable predecessors ---- */
    if (insn->code == OP_IR_PHI) {
        LatticeValue result = lv_top();
        int32_t has_exec_pred = 0;

        for (int32_t i = 0; i < (int32_t)insn->filled; i++) {
            KlrBasicBlock *pred = insn->phi_preds[i];
            KlrEdge *e = klr_find_edge(pred, insn->bb);
            if (e && e->visited) {
                has_exec_pred = 1;
                LatticeValue oper_lv = get_lattice(ctx, insn_oper_value(insn, i));
                result = lv_meet(result, oper_lv);
                if (result.kind == LATTICE_BOTTOM) break;
            }
        }

        if (!has_exec_pred) return lv_top();
        return result;
    }

    /* ---- Binary arithmetic / comparison ---- */
    if (insn->code >= OP_BINARY_ADD && insn->code <= OP_BINARY_GE) {
        KlrValue *lhs_val = insn_oper_value(insn, 0);
        KlrValue *rhs_val = insn_oper_value(insn, 1);

        /* class symbols compare by identity: T == T is true, T1 == T2 is false */
        if ((insn->code == OP_BINARY_EQ || insn->code == OP_BINARY_NE) &&
            is_class_symbol(lhs_val) && is_class_symbol(rhs_val)) {
            int eq = lhs_val == rhs_val;
            if (insn->code == OP_BINARY_NE) eq = !eq;
            return lv_const(klr_const_bool(eq, ctx->fn->module));
        }

        LatticeValue lhs = get_lattice(ctx, lhs_val);
        LatticeValue rhs = get_lattice(ctx, rhs_val);
        return fold_binary(ctx, insn, lhs, rhs);
    }

    /* ---- Logical and/or: short-circuit on a constant operand ---- */
    if (insn->code == OP_LAND || insn->code == OP_LOR) {
        LatticeValue lhs = get_lattice(ctx, insn_oper_value(insn, 0));
        LatticeValue rhs = get_lattice(ctx, insn_oper_value(insn, 1));
        int is_and = insn->code == OP_LAND;

        /* AND: false absorbs, true is identity; OR: true absorbs, false is identity */
        if (lhs.kind == LATTICE_CONST) {
            KlrConst *lc = (KlrConst *)lhs.val;
            ASSERT(lc->which == CONST_BOOL);
            if (lc->bval == is_and) return rhs;
            return lv_const(klr_const_bool(!is_and, ctx->fn->module));
        }
        if (rhs.kind == LATTICE_CONST) {
            KlrConst *rc = (KlrConst *)rhs.val;
            ASSERT(rc->which == CONST_BOOL);
            if (rc->bval == is_and) return lhs;
            return lv_const(klr_const_bool(!is_and, ctx->fn->module));
        }
        if (lhs.kind == LATTICE_BOTTOM || rhs.kind == LATTICE_BOTTOM) return lv_bottom();
        return lv_top();
    }

    /* ---- Local declaration: does not produce a value ---- */
    if (insn->code == OP_IR_LOCAL) {
        return lv_top();
    }

    /* ---- Unary operations: '-', '~' and '!' ---- */
    if (insn->code == OP_UNARY_NEG || insn->code == OP_UNARY_NOT || insn->code == OP_LNOT) {
        LatticeValue operand = get_lattice(ctx, insn_oper_value(insn, 0));
        if (operand.kind != LATTICE_CONST) {
            return operand.kind == LATTICE_BOTTOM ? lv_bottom() : lv_top();
        }
        KlrValue *out =
            klr_fold_unary(insn->code, insn->ts, (KlrConst *)operand.val, ctx->fn->module);
        return out ? lv_const(out) : lv_bottom();
    }

    /* ---- Select: cond ? true_val : false_val ---- */
    if (insn->code == OP_IR_SELECT) {
        KlrValue *cond_val = insn_oper_value(insn, 0);
        LatticeValue cond = get_lattice(ctx, cond_val);
        if (cond.kind == LATTICE_BOTTOM) return lv_bottom();
        if (cond.kind == LATTICE_CONST) {
            KlrConst *cc = (KlrConst *)cond.val;
            ASSERT(cc->which == CONST_BOOL);
            KlrValue *selected_val = cc->bval ? insn_oper_value(insn, 1) : insn_oper_value(insn, 2);
            return get_lattice(ctx, selected_val);
        }
        /* cond is TOP: return TOP, do not speculatively descend */
        return lv_top();
    }

    /* ---- Cast: folded when the value is in the range of the destination ---- */
    if (insn->code == OP_IR_CAST) {
        LatticeValue operand = get_lattice(ctx, insn_oper_value(insn, 0));
        if (operand.kind != LATTICE_CONST) {
            return operand.kind == LATTICE_BOTTOM ? lv_bottom() : lv_top();
        }
        KlrValue *out = klr_fold_cast(insn->ts, (KlrConst *)operand.val, ctx->fn->module);
        return out ? lv_const(out) : lv_bottom();
    }

    /* ---- Constant tuple read: a constant in-range index folds to the item ---- */
    if (insn->code == OP_SEQ_GET) {
        LatticeValue obj = get_lattice(ctx, insn_oper_value(insn, 0));
        LatticeValue idx = get_lattice(ctx, insn_oper_value(insn, 1));
        if (obj.kind == LATTICE_BOTTOM || idx.kind == LATTICE_BOTTOM) return lv_bottom();
        if (obj.kind != LATTICE_CONST || idx.kind != LATTICE_CONST) return lv_top();

        KlrValue *out = klr_fold_seq_get((KlrConst *)obj.val, (KlrConst *)idx.val);
        if (out) return lv_const(out);
        return lv_bottom();
    }

    /* ---- Range field read: a constant range's start / end / step folds ---- */
    if (insn->code == OP_GET_FIELD) {
        LatticeValue obj = get_lattice(ctx, insn_oper_value(insn, 0));
        if (obj.kind != LATTICE_CONST) {
            if (obj.kind == LATTICE_BOTTOM) return lv_bottom();
            return lv_top();
        }
        KlrValue *fld = insn_oper_value(insn, 1);
        KlrValue *out = klr_fold_range_field((KlrConst *)obj.val, fld->name);
        if (out) return lv_const(out);
        return lv_bottom();
    }

    /* ---- Immutable global read: a recorded constant folds ---- */
    if (insn->code == OP_GLOBAL_GET) {
        KlrValue *gvar = insn_oper_value(insn, 0);
        if (gvar->kind != KLR_VALUE_GLOBAL) return lv_bottom();
        KlrGlobal *global = (KlrGlobal *)gvar;
        if (!global->mutable && global->kval && type_allowed_to_prop(global->kval->ts)) {
            return lv_const((KlrValue *)global->kval);
        }
        return lv_bottom();
    }

    /* ---- Calls, loads, and everything else: conservative BOTTOM ---- */
    return lv_bottom();
}

static void push_use_to_eval_wklist(SCCPContext *ctx, KlrValue *val)
{
    log_info("push_use_to_eval_wklist: value %s lattice %s", klr_value_name(val),
             lv_str[get_lattice(ctx, val).kind]);

    KlrUse *use;
    use_foreach(use, val) {
        if (use->is_def) continue;
        KlrInsn *_insn = use->insn;
        if (!_insn) continue;

        if (klr_is_phi((KlrValue *)_insn)) {
            /*
             * PHI nodes: Only schedule if the incoming edge carrying this
             * value is reachable. We break after the first reachable match
             * since pushing the same PHI multiple times is redundant.
             */
            for (int i = 0; i < _insn->num_opers; i++) {
                if (insn_oper_value(_insn, i) == val) {
                    KlrBasicBlock *pred = _insn->phi_preds[i];
                    KlrEdge *e = klr_find_edge(pred, _insn->bb);
                    if (e && e->visited) {
                        log_info("value %s is pushed to re-eval wklist (PHI)",
                                 klr_value_name((KlrValue *)_insn));
                        queue_push(&ctx->ssa_wklist, _insn);
                        break;
                    }
                }
            }
        } else {
            /* Non-PHI instructions: unconditionally schedule for re-evaluation. */
            log_info("value %s is pushed to re-eval wklist", klr_value_name((KlrValue *)_insn));
            queue_push(&ctx->ssa_wklist, _insn);
        }
    }
}

/*
 * Evaluate a terminator instruction and push executable successor edges into the CFG worklist.
 */
static void evaluate_terminator(SCCPContext *ctx, KlrInsn *insn)
{
    switch (insn->code) {
        case OP_JMP: {
            /* Unconditional: all outgoing edges are executable */
            KlrEdge *e;
            edge_out_foreach(e, insn->bb) {
                if (e && !e->visited) {
                    e->visited = true;
                    log_info("edge %s -> %s is pushed to CFG wklist (unconditional jump)",
                             klr_block_name(e->src), klr_block_name(e->dst));
                    queue_push(&ctx->cfg_wklist, e);
                }
            }
            break;
        }

        case OP_IR_JMP_COND: {
            /* Conditional jump: reachability depends on the condition's lattice state */
            KlrValue *cond_val = insn_oper_value(insn, 0);
            KlrBasicBlock *then_bb = insn_oper_value_as_bb(insn, 2);
            KlrBasicBlock *else_bb = insn_oper_value_as_bb(insn, 3);

            LatticeValue cond_lv = get_lattice(ctx, cond_val);

            if (cond_lv.kind == LATTICE_CONST) {
                /* Condition is a known constant: only the taken branch is reachable */
                KlrConst *cc = (KlrConst *)cond_lv.val;
                bool is_true = (cc->which == CONST_BOOL) && cc->bval;
                KlrBasicBlock *taken_bb = is_true ? then_bb : else_bb;

                KlrEdge *e = klr_find_edge(insn->bb, taken_bb);
                if (e && !e->visited) {
                    e->visited = true;
                    log_info("bb %s is pushed to CFG wklist(cond is const %s)",
                             klr_block_name(taken_bb), is_true ? "true" : "false");
                    queue_push(&ctx->cfg_wklist, e);
                }

            } else if (cond_lv.kind == LATTICE_BOTTOM) {
                /* Condition is varying/conflict: both branches are potentially reachable */
                KlrEdge *e;
                edge_out_foreach(e, insn->bb) {
                    if (e && !e->visited) {
                        e->visited = true;
                        log_info(
                            "bb %s is pushed to CFG wklist(cond is BOTTOM, both branches "
                            "reachable)",
                            klr_block_name(e->src));
                        queue_push(&ctx->cfg_wklist, e);
                    }
                }
            }
            /* If LATTICE_TOP: condition is unknown, no edges are reachable yet. Do nothing. */
            break;
        }

        default: {
            // OP_RET & OP_RET_VOID: do not have outgoing CFG edges
            ASSERT(insn->code == OP_RET || insn->code == OP_RET_VOID);
            log_info("terminator %s has no outgoing edges, nothing to push to CFG wklist",
                     klr_value_name((KlrValue *)insn));
            break;
        }
    }
}

/* record the constant of an immutable global set, for later global_get folds */
static void record_global_set(SCCPContext *ctx, KlrInsn *insn)
{
    KlrValue *gvar = insn_oper_value(insn, 0);
    if (gvar->kind != KLR_VALUE_GLOBAL) return;
    KlrGlobal *global = (KlrGlobal *)gvar;
    if (global->mutable) return;

    LatticeValue src = get_lattice(ctx, insn_oper_value(insn, 1));
    if (src.kind != LATTICE_CONST) return;
    KlrConst *c = (KlrConst *)src.val;
    if (type_allowed_to_prop(c->ts)) global->kval = c;
}

/* first reach: evaluate everything in the block */
static void process_all_insns(SCCPContext *ctx, KlrBasicBlock *bb)
{
    bb->visited = 1;
    log_info("[SCCP] block %s becomes reachable", klr_block_name(bb));

    /* Evaluate all PHIs (full evaluation) */
    KlrInsn *insn;
    insn_foreach(insn, bb) {
        if (!klr_is_phi((KlrValue *)insn)) break;
        LatticeValue lv = eval_insn(ctx, insn);
        if (set_lattice(ctx, (KlrValue *)insn, lv)) {
            push_use_to_eval_wklist(ctx, (KlrValue *)insn);
        }
    }

    /* Evaluate non-PHI data instructions */
    insn_foreach(insn, bb) {
        if (klr_is_phi((KlrValue *)insn)) continue;

        if (insn_is_terminator(insn)) {
            ASSERT(insn_last(bb) == insn);
            evaluate_terminator(ctx, insn);
            break; /* terminator is the last instruction */
        }

        /* Special case: move propagates source lattice to target local */
        if (insn->code == OP_MOVE) {
            KlrValue *target = insn_oper_value(insn, 0); /* local */
            KlrValue *source = insn_oper_value(insn, 1); /* value */
            LatticeValue src_lv = get_lattice(ctx, source);
            if (set_lattice(ctx, (KlrValue *)target, src_lv)) {
                push_use_to_eval_wklist(ctx, (KlrValue *)target);
            }
            continue;
        }

        /* Special case: an immutable global set records its constant */
        if (insn->code == OP_GLOBAL_SET) {
            record_global_set(ctx, insn);
            continue;
        }

        LatticeValue lv = eval_insn(ctx, insn);
        if (set_lattice(ctx, (KlrValue *)insn, lv)) {
            push_use_to_eval_wklist(ctx, (KlrValue *)insn);
        }
    }
}

/* Incrementally update PHI nodes when a new incoming edge becomes reachable */
static void process_phi_incr(SCCPContext *ctx, KlrBasicBlock *pred, KlrBasicBlock *bb)
{
    log_info(
        "[SCCP] block %s is already reachable, incrementally update PHIs with new edge from %s",
        klr_block_name(bb), klr_block_name(pred));

    KlrInsn *insn;

    /* PHIs are guaranteed to be at the very beginning of the basic block */
    insn_foreach(insn, bb) {
        if (!klr_is_phi((KlrValue *)insn)) break;

        /* Short-circuit optimization: if PHI is already BOTTOM, it cannot descend further */
        LatticeValue old_lv = get_lattice(ctx, (KlrValue *)insn);
        if (old_lv.kind == LATTICE_BOTTOM) continue;

        /*
         * Calculate the lattice contribution exclusively from this newly reachable edge.
         * (Handles the rare case where a single edge carries multiple operands for the same PHI).
         */
        LatticeValue edge_contrib = lv_top();
        for (int i = 0; i < insn->num_opers; i++) {
            if (insn->phi_preds[i] == pred) {
                KlrValue *_v = insn_oper_value(insn, i);
                LatticeValue op_lv = get_lattice(ctx, _v);
                edge_contrib = lv_meet(edge_contrib, op_lv);
            }
        }

        /*
         * Pass the edge's contribution to set_lattice.
         * set_lattice will internally compute: meet(old_lv, edge_contrib).
         * This avoids redundant meet operations and keeps the logic extremely clean.
         */
        if (set_lattice(ctx, (KlrValue *)insn, edge_contrib)) {
            push_use_to_eval_wklist(ctx, (KlrValue *)insn);
        }
    }

    log_info("[SCCP] finished incrementally updating PHIs for block %s", klr_block_name(bb));
}

/* Process one CFG worklist item */
static void process_cfg_edge(SCCPContext *ctx, KlrEdge *edge)
{
    KlrBasicBlock *bb = edge->dst;

    if (bb->visited) {
        /* Block already visited: incrementally update PHIs with new edge's operands */
        KlrBasicBlock *pred = edge->src;
        process_phi_incr(ctx, pred, bb);
    } else {
        /* First time visiting this block: full evaluation of all instructions */
        process_all_insns(ctx, bb);
    }
}

static void process_ssa_value(SCCPContext *ctx, KlrValue *val)
{
    log_info("re-eval value %s", klr_value_name(val));

    if (!klr_is_insn(val)) return;

    KlrInsn *insn = (KlrInsn *)val;

    if (insn_is_terminator(insn)) {
        /* Re-evaluate terminator: may discover new executable edges
         * when the branch condition descends from TOP to CONST/BOTTOM. */
        if (!insn->bb->visited) return;
        evaluate_terminator(ctx, insn);
        return;
    }

    /* Special case: move does not produce an SSA value.
     * It writes source lattice to the target local. */
    if (insn->code == OP_MOVE) {
        KlrValue *target = insn_oper_value(insn, 0); /* local */
        KlrValue *source = insn_oper_value(insn, 1); /* value */
        LatticeValue src_lv = get_lattice(ctx, source);
        if (set_lattice(ctx, target, src_lv)) {
            log_info("re-eval move: target %s lattice updated to %s", klr_value_name(target),
                     lv_str[src_lv.kind]);
            push_use_to_eval_wklist(ctx, target);
        }
        return;
    }

    /* Special case: an immutable global set records its constant */
    if (insn->code == OP_GLOBAL_SET) {
        record_global_set(ctx, insn);
        return;
    }

    /* Re-evaluate instruction */
    LatticeValue new_lv = eval_insn(ctx, insn);
    if (set_lattice(ctx, val, new_lv)) {
        log_info("re-eval insn: %s lattice updated to %s", klr_value_name(val),
                 lv_str[new_lv.kind]);
        push_use_to_eval_wklist(ctx, val);
    }
}

static void sccp_analyze(SCCPContext *ctx)
{
    KlrFunc *fn = ctx->fn;

    /*
     * Seed the analysis: push the edge from the start-block sentinel
     * into the CFG worklist. This marks the real entry block reachable.
     */
    KlrEdge *entry_edge = edge_out_first(fn->sbb);
    if (entry_edge) {
        ASSERT(!entry_edge->visited);
        entry_edge->visited = 1;
        queue_push(&ctx->cfg_wklist, entry_edge);
    }

    /* Main analysis loop: alternate between CFG and SSA worklists */
    while (!queue_empty(&ctx->cfg_wklist) || !queue_empty(&ctx->ssa_wklist)) {
        while (!queue_empty(&ctx->cfg_wklist)) {
            KlrEdge *edge = queue_pop(&ctx->cfg_wklist);
            process_cfg_edge(ctx, edge);
        }

        while (!queue_empty(&ctx->ssa_wklist)) {
            KlrValue *val = queue_pop(&ctx->ssa_wklist);
            process_ssa_value(ctx, val);
        }
    }
}

/* the constant operand of an instruction, or NULL when it is not constant */
static KlrConst *operand_const(SCCPContext *ctx, KlrInsn *insn, int i)
{
    if (i >= insn->num_opers) return NULL;
    KlrValue *val = insn_oper_value(insn, i);
    if (!val) return NULL;
    LatticeValue lv = get_lattice(ctx, val);
    if (lv.kind == LATTICE_CONST && klr_is_const(lv.val)) return (KlrConst *)lv.val;
    return NULL;
}

/* lattice map equality, defined below near the pass entry */
static int __lattice_equal__(void *a, void *b);

/*
 * A dead block: not reachable from the entry, and not one of the sentinels.
 * The sentinels carry no real instructions and are never marked reachable.
 */
static int is_dead_block(SCCPContext *ctx, KlrBasicBlock *bb)
{
    if (bb->visited) return 0;
    if (bb == ctx->fn->sbb || bb == ctx->fn->ebb) return 0;
    return 1;
}

/*
 * Diagnose the dead blocks too, to match -O1's const_copy_prop, which walks
 * every block and reports a constant error (division by zero, overflow, a bad
 * cast) or a nil-unwrap warning even inside an 'if false' branch. SCCP only
 * evaluates reachable blocks, so the dead ones keep TOP lattices and would
 * otherwise go undiagnosed.
 *
 * A shadow context carries a copy of the reachable fixed point and re-evaluates
 * only the dead blocks, in layout order, to a local fixed point. It feeds the
 * diagnostics alone: the rewrite still runs on the real context, and the dead
 * blocks are erased there. PHIs are forced to BOTTOM (a reachable phi's constant
 * need not hold on a dead path; -O1 has no phi and folds no loop-carried or
 * merged value), terminators are skipped, and a global_set is not recorded: it
 * never runs, and writing global->kval from dead code would leak a constant into
 * other functions.
 */
static void sccp_diagnose_dead_blocks(SCCPContext *ctx)
{
    KlrFunc *fn = ctx->fn;

    /* nothing to do when every block is reachable */
    int has_dead = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        if (is_dead_block(ctx, bb)) {
            has_dead = 1;
            break;
        }
    }
    if (!has_dead) return;

    SCCPContext shadow;
    shadow.fn = fn;
    hashmap_init(&shadow.lattice, __lattice_equal__);
    init_queue(&shadow.cfg_wklist);
    init_queue(&shadow.ssa_wklist);

    /* seed the shadow with the reachable fixed point */
    HashMapIter it;
    hashmap_iter_init(&ctx->lattice, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        LatticeEntry *e = (LatticeEntry *)hashmap_iter_entry(&it);
        LatticeEntry *copy = mm_alloc_obj(copy);
        hashmap_entry_init(copy, mem_hash(&e->key, sizeof(void *)));
        copy->key = e->key;
        copy->lv = e->lv;
        hashmap_put_only(&shadow.lattice, copy);
    }

    /*
     * A phi folds to a constant in the reachable analysis only because some of
     * its predecessors are dead; that constant need not hold on a dead path. A
     * loop header's phi is the entry value, yet the dead body would see the
     * back-edge value, so diagnosing the body with it is unsound. Treat every
     * phi as overdefined here, as -O1 has no phi and does not fold a
     * loop-carried or merged value to a constant.
     */
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!klr_is_phi((KlrValue *)insn)) break;
            set_lattice(&shadow, (KlrValue *)insn, lv_bottom());
        }
    }

    /*
     * Evaluate the dead blocks to a local fixed point. The lattice only
     * descends (TOP -> CONST -> BOTTOM), so the loop terminates; the layout
     * order carries a let chain forward, and a further round picks up a
     * reference that points back to a later block.
     */
    int changed = 1;
    while (changed) {
        changed = 0;
        basic_block_foreach(bb, fn) {
            if (!is_dead_block(ctx, bb)) continue;
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                if (klr_is_phi((KlrValue *)insn)) continue;
                if (insn_is_terminator(insn)) continue;

                /* a move forwards the source lattice to the target local */
                if (insn->code == OP_MOVE) {
                    KlrValue *target = insn_oper_value(insn, 0);
                    KlrValue *source = insn_oper_value(insn, 1);
                    LatticeValue src_lv = get_lattice(&shadow, source);
                    if (set_lattice(&shadow, target, src_lv)) changed = 1;
                    continue;
                }

                /* a global_set never runs here: do not record its constant */
                if (insn->code == OP_GLOBAL_SET) continue;

                LatticeValue lv = eval_insn(&shadow, insn);
                if (set_lattice(&shadow, (KlrValue *)insn, lv)) changed = 1;
            }
        }
    }

    /* diagnose with the shadow constants; INLINED exemption and nil dedup unchanged */
    basic_block_foreach(bb, fn) {
        if (!is_dead_block(ctx, bb)) continue;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (klr_is_phi((KlrValue *)insn)) continue;
            KlrConst *lhs = operand_const(&shadow, insn, 0);
            KlrConst *rhs = operand_const(&shadow, insn, 1);
            klr_sccp_diagnose(insn, lhs, rhs, fn->module);
        }
    }

    hashmap_fini(&shadow.lattice, NULL, NULL);
}

/*
 * Report compile-time diagnostics on the final constants, after the analysis
 * fixed point and before the rewrite. Reachable blocks use the real lattice;
 * dead blocks are diagnosed through a shadow re-evaluation so that -O2 reports
 * the same constant errors and nil-unwrap warnings as -O1. PHIs are skipped,
 * and inlined instructions are exempt inside klr_sccp_diagnose.
 */
static void sccp_diagnose(SCCPContext *ctx)
{
    KlrFunc *fn = ctx->fn;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        if (!bb->visited) continue;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (klr_is_phi((KlrValue *)insn)) continue;
            KlrConst *lhs = operand_const(ctx, insn, 0);
            KlrConst *rhs = operand_const(ctx, insn, 1);
            klr_sccp_diagnose(insn, lhs, rhs, fn->module);
        }
    }

    sccp_diagnose_dead_blocks(ctx);
}

/* 'x!' with 'x' a nil: keep the cast so isel lowers it to nil_check (runtime panic) */
static int is_nil_unwrap_use(KlrInsn *insn, KlrValue *val)
{
    if (insn->code != OP_IR_CAST || !klr_is_const_none(val) || type_is_optional(insn->ts)) {
        return 0;
    }
    return 1;
}

/* replace_all_uses_with, but a nil is not propagated into the unwrapping cast */
static int replace_uses_except_nil_unwrap(KlrValue *val, KlrValue *def)
{
    if (!klr_is_const_none(val)) return replace_all_uses_with(val, def);

    int changed = 0;
    KlrUse *use, *next;
    use_foreach_safe(use, next, def) {
        KlrInsn *insn = use->insn;
        if (insn->code == OP_MOVE && use->oper == &insn->opers[0]) continue;
        if (is_nil_unwrap_use(insn, val)) continue;
        set_operand(use->oper, insn, val);
        changed = 1;
    }
    return changed;
}

/*
 * Replace constants via RAUW
 *
 * For each SSA value whose lattice is CONST, replace all uses
 * with the known constant. Skip phi nodes (handled later by DCE
 * after branch folding) and values that are already constants.
 */
static void replace_constants(SCCPContext *ctx, KlrFunc *fn)
{
    KlrBasicBlock *bb;

    basic_block_foreach(bb, fn) {
        KlrInsn *insn, *nxt_insn;
        insn_foreach_safe(insn, nxt_insn, bb) {
            /* Skip phi nodes — they'll be cleaned up by DCE */
            if (klr_is_phi((KlrValue *)insn)) continue;

            /* Skip terminators — branch folding handles them */
            if (insn_is_terminator(insn)) continue;

            /* Check if this instruction has a known constant lattice value */
            LatticeValue lv = get_lattice(ctx, (KlrValue *)insn);
            if (lv.kind != LATTICE_CONST) continue;

            log_info("[sccp-rewrite] replace const:");
            log_insn(insn);

            /*
             * RAUW: replace all uses of this insn with the constant, but a nil
             * stays out of an unwrapping cast (isel lowers it to nil_check)
             */
            replace_uses_except_nil_unwrap(lv.val, (KlrValue *)insn);
        }
    }
}

/**
 * Remove all phi operands in @succ that reference @pred as predecessor.
 * Used when an edge pred→succ is being removed (branch folding,
 * unreachable block removal, etc.) to maintain SSA invariant.
 */
static void remove_phi_operands_for_pred(KlrBasicBlock *succ, KlrBasicBlock *pred)
{
    KlrInsn *insn;
    insn_foreach(insn, succ) {
        if (!klr_is_phi((KlrValue *)insn)) break;

        for (int i = 0; i < insn->filled; i++) {
            if (insn->phi_preds[i] != pred) continue;

            /* Clear operand (decrements use_count) */
            clear_operand_at(insn, i);

            /* Shift last entry into slot i */
            int last = insn->filled - 1;
            if (i != last) {
                insn->phi_preds[i] = insn->phi_preds[last];
                set_operand_at(insn, i, insn_oper_value(insn, last));
            }
            clear_operand_at(insn, last);
            insn->filled--;
            i--; /* re-check slot i after swap */
        }

        /*
         * the slots past `filled` are cleared: the consumers of a phi walk its
         * operands up to num_opers, which must not pass a NULL one
         */
        insn->num_opers = insn->filled;
    }
}

/*
 * Fold conditional branches
 *
 * If a conditional branch has a known-constant condition, fold it
 * to an unconditional jump to the taken branch.
 */
static void fold_branches(SCCPContext *ctx, KlrFunc *fn)
{
    KlrBasicBlock *bb;

    basic_block_foreach(bb, fn) {
        KlrInsn *insn = insn_last(bb);
        if (!insn || insn->code != OP_IR_JMP_COND) continue;

        /* Read lattice of the condition operand */
        LatticeValue lv = get_lattice(ctx, insn_oper_value(insn, 0));
        if (lv.kind != LATTICE_CONST) continue;

        KlrConst *cc = (KlrConst *)lv.val;
        if (cc->which != CONST_BOOL) continue;

        int taken = cc->bval;
        /* Operand 2 = then block, operand 3 = else block */
        int index = taken ? 2 : 3;
        KlrBasicBlock *dst = insn_oper_value_as_bb(insn, index);
        ASSERT(dst->kind == KLR_VALUE_BLOCK);

        log_info("[sccp-rewrite] fold branch in '%%%s' -> '%%%s' (cond=%d)", klr_block_name(bb),
                 klr_block_name(dst), taken);

        index = taken ? 3 : 2;
        KlrBasicBlock *dropped_bb = insn_oper_value_as_bb(insn, index);
        if (dst != dropped_bb) {
            remove_phi_operands_for_pred(dropped_bb, bb);
        }

        /* Remove all outgoing edges and the conditional jump */
        klr_remove_all_out_edges(bb);
        klr_erase_insn(insn);

        /* Add unconditional jump to the target */
        KlrBuilder bldr;
        klr_builder_end(&bldr, bb);
        klr_build_jmp(&bldr, dst);
    }
}

/*
 * Fold select instructions whose condition is a known constant.
 * Replaces the select with its chosen operand and removes the instruction.
 */
static int fold_select(KlrFunc *fn)
{
    int changed = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn, *nxt;
        insn_foreach_safe(insn, nxt, bb) {
            if (insn->code != OP_IR_SELECT) continue;

            KlrValue *cond = insn_oper_value(insn, 0);
            if (!klr_is_const(cond)) continue;
            KlrConst *c = (KlrConst *)cond;
            if (c->which != CONST_BOOL) continue;

            int idx = c->bval ? 1 : 2;
            KlrValue *selected = insn_oper_value(insn, idx);

            log_info("[fold-select] replacing select with %s", klr_value_name(selected));
            replace_all_uses_with(selected, (KlrValue *)insn);
            // klr_erase_insn(insn);
            changed = 1;
        }
    }
    return changed;
}

/*
 * Remove unreachable blocks
 *
 * BFS from the entry block (via sbb) to mark reachable blocks,
 * then erase any unvisited blocks.
 */
static int remove_unreachable_blocks(KlrFunc *fn)
{
    int changed = 0;

    /* Clear visited flags */
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        bb->visited = 0;
    }

    /* BFS from sbb to mark reachable blocks */
    QUEUE(wklist);
    fn->sbb->visited = 1;
    queue_push(&wklist, fn->sbb);

    while (!queue_empty(&wklist)) {
        KlrBasicBlock *cur = queue_pop(&wklist);
        KlrBasicBlock *succ;
        bb_succ_foreach(succ, cur) {
            if (succ == fn->ebb) continue;
            if (!succ->visited) {
                succ->visited = 1;
                queue_push(&wklist, succ);
            }
        }
    }

    /* Phase 1: Clean up phi nodes in reachable successors of unreachable blocks */
    basic_block_foreach(bb, fn) {
        if (!bb->visited) { /* bb is unreachable */
            KlrEdge *edge, *nxt_edge;
            edge_out_foreach_safe(edge, nxt_edge, bb) {
                KlrBasicBlock *succ = edge->dst;
                if (succ->visited) remove_phi_operands_for_pred(succ, bb);
            }
        }
    }

    /*
     * Phase 2: the unreachable blocks use the values of each other, e.g. a loop header
     * is used by its body; a value is erased only when nothing uses it any more, so
     * these uses are dropped first, in every block before any block is erased
     */
    for (int pass = 0; pass < 2; pass++) {
        basic_block_foreach(bb, fn) {
            if (bb->visited) continue;
            KlrInsn *insn, *nxt;
            insn_foreach_safe(insn, nxt, bb) {
                for (int i = 0; i < insn->num_opers; i++) {
                    KlrValue *val = insn_oper_value(insn, i);
                    if (!val) continue;

                    /*
                     * a jump target is a block operand, not an insn: a continue or a
                     * back-edge targets a block erased before this one, so its use
                     * must be dropped here as well, or fini_use of the later-erased
                     * jump writes the use_list of an already freed block
                     */
                    int dead_ref = 0;
                    if (klr_is_insn(val)) {
                        dead_ref = !((KlrInsn *)val)->bb->visited;
                    } else if (val->kind == KLR_VALUE_BLOCK) {
                        dead_ref = !((KlrBasicBlock *)val)->visited;
                    }
                    if (!dead_ref) continue;

                    if (insn_operand(insn, i)->use.is_def != pass) continue;
                    if (pass) {
                        /*
                         * erasing the last move of a local erases the local too, which
                         * needs its reads to be gone: they are dropped by the first pass
                         */
                        klr_erase_insn(insn);
                        break;
                    }
                    clear_operand_at(insn, i);
                }
            }
        }
    }

    /* Phase 3: Now safe to erase unreachable blocks */
    KlrBasicBlock *nxt;
    basic_block_foreach_safe(bb, nxt, fn) {
        if (!bb->visited) {
            log_info("[sccp-rewrite] erase unreachable block '%%%s'", klr_block_name(bb));
            klr_erase_block(bb);
            changed = 1;
        } else {
            /* only reset surviving blocks: klr_erase_block already freed bb */
            bb->visited = 0;
        }
    }

    fn->sbb->visited = 0;
    return changed;
}

/*
 * Simplify conditional branches where both targets are the same block.
 * This can happen after other CFG optimizations (e.g., remove_only_jump_block).
 * Returns 1 if any branch was folded, 0 otherwise.
 */
static int fold_identical_branches(KlrFunc *fn)
{
    int changed = 0;
    KlrBasicBlock *bb;

    basic_block_foreach(bb, fn) {
        KlrInsn *insn = insn_last(bb);
        if (!insn || insn->code != OP_IR_JMP_COND) continue;

        KlrBasicBlock *then_bb = (KlrBasicBlock *)insn_oper_value(insn, 2);
        KlrBasicBlock *else_bb = (KlrBasicBlock *)insn_oper_value(insn, 3);

        if (then_bb != else_bb) continue;

        /* Safety: if the target block has any PHI, we cannot fold blindly.
         * (The original klr_remove_only_jump_block will preserve such blocks,
         *  but we check here anyway.)
         */
        // KlrInsn *first = insn_first(then_bb);
        // if (first && first->code == OP_IR_PHI) {
        //     log_info("[fold-identical] skip folding, target block has PHI");
        //     continue;
        // }

        log_info("[simplify] fold identical branch in '%%%s' -> '%%%s'", klr_block_name(bb),
                 klr_block_name(then_bb));

        klr_remove_all_out_edges(bb);
        klr_erase_insn(insn);
        KlrBuilder bldr;
        klr_builder_end(&bldr, bb);
        klr_build_jmp(&bldr, then_bb);
        changed = 1;
    }

    return changed;
}

/*
 * For each basic block that has exactly one predecessor, replace all its PHI nodes
 * with their sole operand and delete the PHI nodes. This simplifies the IR and
 * avoids issues when merging blocks with a PHI that references the merging destination.
 */
static int simplify_single_pred_phi(KlrFunc *fn)
{
    int changed = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        if (bb->num_inedges != 1) continue;
        KlrEdge *in = edge_in_first(bb);
        KlrBasicBlock *pred = in->src;

        KlrInsn *insn, *nxt;
        insn_foreach_safe(insn, nxt, bb) {
            if (insn->code != OP_IR_PHI) break;
            // This PHI must have exactly one operand (since only one predecessor)
            ASSERT(insn->filled == 1 && insn->phi_preds[0] == pred);
            KlrValue *val = insn_oper_value(insn, 0);
            // Replace all uses of this PHI with its operand
            replace_all_uses_with(val, (KlrValue *)insn);
            // Erase the PHI instruction
            klr_erase_insn(insn);
            changed = 1;
        }
    }
    return changed;
}

/*
 * The comparison with the inverted result, or 0 when it has none: `!(a < b)` is
 * not `a >= b` for floats, both are false when a or b is NaN; `==` and `!=` are
 * inverses for any type.
 */
static OpCode invert_cmp(KlrInsn *cmp)
{
    if (cmp->num_opers != 2) return 0;
    int is_float = type_is_float(insn_oper_ts(cmp, 0)) || type_is_float(insn_oper_ts(cmp, 1));
    switch (cmp->code) {
        case OP_BINARY_EQ:
            return OP_BINARY_NE;
        case OP_BINARY_NE:
            return OP_BINARY_EQ;
        case OP_BINARY_LT:
            if (is_float) return 0;
            return OP_BINARY_GE;
        case OP_BINARY_LE:
            if (is_float) return 0;
            return OP_BINARY_GT;
        case OP_BINARY_GT:
            if (is_float) return 0;
            return OP_BINARY_LE;
        case OP_BINARY_GE:
            if (is_float) return 0;
            return OP_BINARY_LT;
        default:
            return 0;
    }
}

/*
 * Logical-not peepholes the lattice cannot fold:
 *   lnot (lnot %x)   -> %x
 *   lnot (lt %a, %b) -> ge %a, %b   (the comparison has no other use; not for floats)
 * The constant case (lnot true -> false) is already folded by the lattice.
 */
static int fold_lnot(KlrFunc *fn)
{
    int changed = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn, *nxt;
        insn_foreach_safe(insn, nxt, bb) {
            if (insn->code != OP_LNOT) continue;
            KlrValue *val = insn_oper_value(insn, 0);

            /* a dead lnot must not flip its comparison (again and again) */
            if (insn->use_count == 0 || !klr_is_insn(val)) continue;

            KlrInsn *def = (KlrInsn *)val;
            if (def->code == OP_LNOT) {
                replace_all_uses_with(insn_oper_value(def, 0), (KlrValue *)insn);
                changed = 1;
                continue;
            }

            OpCode inv = invert_cmp(def);
            if (inv && def->use_count == 1) {
                def->code = inv;
                replace_all_uses_with(val, (KlrValue *)insn);
                changed = 1;
            }
        }
    }
    return changed;
}

static void sccp_rewrite(SCCPContext *ctx)
{
    replace_constants(ctx, ctx->fn);
    fold_branches(ctx, ctx->fn);
    fold_select(ctx->fn);

    int changed = 1;
    while (changed) {
        changed = 0;
        changed |= fold_identical_branches(ctx->fn);
        changed |= remove_unreachable_blocks(ctx->fn);
        changed |= klr_remove_only_jump_block(ctx->fn, NULL);
        changed |= simplify_single_pred_phi(ctx->fn);
        changed |= klr_merge_block_pass(ctx->fn, NULL);
        changed |= fold_lnot(ctx->fn);
        changed |= klr_dce_pass(ctx->fn, NULL);
    }
}

static int __lattice_equal__(void *a, void *b)
{
    return ((LatticeEntry *)a)->key == ((LatticeEntry *)b)->key;
}

/*
 * the instructions and the edges of the function: the rewrite only removes
 * either, so a change of the function shows in it
 */
static int func_size(KlrFunc *fn)
{
    int size = fn->sbb->num_outedges + fn->ebb->num_outedges;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        size += bb->num_insns + bb->num_outedges;
    }
    return size;
}

/* returns whether the rewrite changed the function */
int klr_sccp_pass(KlrFunc *fn)
{
    SCCPContext ctx;
    ctx.fn = fn;
    init_queue(&ctx.cfg_wklist);
    init_queue(&ctx.ssa_wklist);
    hashmap_init(&ctx.lattice, __lattice_equal__);

    /*
     * Clear visited flags from any previous pass: the blocks for the rewrite,
     * the edges for the analysis, which marks the executable ones
     */
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        bb->visited = 0;
    }
    KlrEdge *edge;
    list_foreach(edge, link, &fn->edge_list) {
        edge->visited = 0;
    }

    int size = func_size(fn);

    sccp_analyze(&ctx);
    sccp_diagnose(&ctx);
    sccp_rewrite(&ctx);

    hashmap_fini(&ctx.lattice, NULL, NULL);
    return func_size(fn) != size;
}

/* returns the number of functions the pass changed */
int kl_do_sccp(KlrModule *m)
{
    if (!m || m->errors > 0) return 0;

    int changed = 0;

    KlrFunc *fn;
    func_foreach(fn, m) {
        changed += klr_sccp_pass(fn);
        if (dump_ssa_enabled()) {
            fprintf(stdout, "--- IR Dump After sccp [@%s] ---\n", fn->name);
            klr_print_func(fn, stdout);
        }
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            changed += klr_sccp_pass(fn);
            if (dump_ssa_enabled()) {
                fprintf(stdout, "--- IR Dump After sccp [@%s::%s] ---\n", kls->name, fn->name);
                klr_print_func(fn, stdout);
            }
        }
    }

    return changed;
}

#ifdef __cplusplus
}
#endif
