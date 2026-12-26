/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Copy propagation for the de-SSA cleanup.
 *
 * After phi coalescing the IR is non-SSA again, but the `let` bindings irgen
 * emitted (a CONST local plus a single move) are still there: the SSA pipeline
 * runs no const-copy-prop, so without this pass they survive to the back end.
 *
 * Only `let` copies are forwarded, and globally: a let has a single definition,
 * so its source can replace every use. No operation is folded here — SCCP already
 * folded what is safe with run-time semantics, and the operations it left (a
 * trapping division, a wrapping addition) must keep those semantics, not the
 * front-end's literal ones. `var` locals, including the de-SSA class locals, are
 * mutable and are left untouched.
 *
 * The one cast this pass removes is the unwrap of a function ('f!'), which is a
 * no-op rather than a fold: phi coalescing is what puts the function symbol into
 * the cast, so SCCP never sees that shape.
 */

#include "cmd.h"
#include "ir.h"
#include "opt.h"

#ifdef __cplusplus
extern "C" {
#endif

static int is_number_type(TypeSpec *ts)
{
    return ts && (ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16);
}

static int is_number_type_change(TypeSpec *dst, TypeSpec *src)
{
    return is_number_type(dst) && is_number_type(src) && !type_spec_equal_exact(dst, src);
}

/*
 * 'x!' with 'x' being nil: keep 'x' so isel lowers the cast to a nil_check,
 * which panics at run time
 */
static int is_nil_unwrap(KlrInsn *insn, KlrValue *val)
{
    if (insn->code != OP_IR_CAST || !klr_is_const_none(val) || type_is_optional(insn->ts)) {
        return 0;
    }
    if (!(insn->flags & KLR_INSN_FLAGS_NIL_WARNED)) {
        klr_warn(&insn->loc, "forced unwrap ('!') of a nil value");
        insn->flags |= KLR_INSN_FLAGS_NIL_WARNED;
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
        if (is_nil_unwrap(insn, val)) continue;
        set_operand(use->oper, insn, val);
        changed = 1;
    }
    return changed;
}

/*
 * Forward the source of `move %dst, %src` into every use of a let `dst`.
 * The dead move and its local are erased by the DCE that follows.
 */
static int propagate_let_move(KlrInsn *insn)
{
    KlrValue *_dst = insn_oper_value(insn, 0);
    KlrValue *src = insn_oper_value(insn, 1);
    ASSERT(klr_is_local(_dst));
    KlrInsn *dst = (KlrInsn *)_dst;
    if (!(dst->flags & KLR_INSN_FLAGS_CONST)) return 0;

    /* a self-move carries no information; forwarding it would never converge */
    if (src == _dst) return 0;

    /*
     * a `var` source may be assigned again after this move: `var y = a;
     * let t = y; y = 5; return t` must return a, not 5
     */
    if (klr_is_local(src) && !(((KlrInsn *)src)->flags & KLR_INSN_FLAGS_CONST)) return 0;

    /*
     * a number moved into a local of another number type, e.g.
     * 'let v int64 = int8(-5)': forwarding would change the type of the
     * operations on the local, e.g. 'v + 1' would become an int8 add
     */
    if (is_number_type_change(dst->ts, src->ts)) return 0;

    /* debug profile (-g): keep named lets alive for the debugger */
    if (simple_ra_enabled()) return 0;

    if (type_allowed_to_prop(src->ts)) {
        return replace_uses_except_nil_unwrap(src, _dst);
    }

    if (klr_is_insn(src)) {
        KlrInsn *src_insn = (KlrInsn *)src;
        /* an aggregate let bound to another local: still a single definition */
        if (src_insn->code == OP_IR_LOCAL) return replace_all_uses_with(src, _dst);
        /* an interface value created once and consumed only by this move */
        if ((src_insn->code == OP_MAKE_INTF || src_insn->code == OP_UPCAST_INTF) &&
            src->use_count == 1) {
            return replace_all_uses_with(src, _dst);
        }
    }

    return 0;
}

/*
 * 'f!' with 'f' a function symbol: a function is never nil, so the unwrap does
 * nothing and the cast goes away, matching -O1's const-copy-prop
 * (const_copy_prop.c:1432-1441). The prototype must match exactly, a cast to a
 * different function type is a real conversion and stays.
 */
static int fold_func_unwrap(KlrInsn *insn)
{
    if (insn->error) return 0;

    KlrValue *src = insn_oper_value(insn, 0);
    TypeSpec *proto = NULL;
    if (klr_is_func(src)) {
        proto = ((KlrFunc *)src)->proto;
    } else if (klr_is_extfunc(src)) {
        proto = ((KlrExtFunc *)src)->proto;
    }
    if (!proto) return 0;

    if (!type_spec_equal_exact(proto, insn->ts)) return 0;

    return replace_all_uses_with(src, (KlrValue *)insn);
}

/* returns the number of let moves forwarded and function unwraps removed */
int klr_ssa_copy_prop_pass(KlrFunc *fn)
{
    int total = 0;
    int changed = 1;
    while (changed) {
        changed = 0;
        KlrBasicBlock *bb;
        basic_block_foreach(bb, fn) {
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                int forwarded = 0;
                if (insn->code == OP_MOVE) {
                    forwarded = propagate_let_move(insn);
                } else if (insn->code == OP_IR_CAST) {
                    forwarded = fold_func_unwrap(insn);
                }
                if (forwarded) {
                    changed = 1;
                    total++;
                }
            }
        }
    }
    return total;
}

#ifdef __cplusplus
}
#endif
