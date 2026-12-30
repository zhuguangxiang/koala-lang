/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <math.h>
#include "cmd.h"
#include "ir.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _BinaryRule {
    // ir opcode
    OpCode ir_op;
    // reg-reg
    OpCode reg_op;
    // reg-imm
    OpCode imm_op;
    // whether this op is commutative (can swap lhs/rhs when lhs is const)
    int commutative;
    // whether imm form is allowed
    int allow_imm;
} BinaryRule;

// clang-format off

static BinaryRule int_rules[] = {
    { OP_BINARY_ADD, OP_INT_ADD, OP_INT_ADD_IMM, 1, 1 },
    { OP_BINARY_SUB, OP_INT_SUB, OP_INT_SUB_IMM, 0, 1 },
    { OP_BINARY_MUL, OP_INT_MUL, OP_INT_MUL_IMM, 1, 1 },
    { OP_BINARY_DIV, OP_INT_DIV, OP_INT_DIV_IMM, 0, 1 },
    { OP_BINARY_MOD, OP_INT_MOD, OP_INT_MOD_IMM, 0, 1 },

    { OP_BINARY_AND, OP_INT_AND, OP_INT_AND_IMM, 1, 1 },
    { OP_BINARY_OR, OP_INT_OR, OP_INT_OR_IMM, 1, 1 },
    { OP_BINARY_XOR, OP_INT_XOR, OP_INT_XOR_IMM, 1, 1 },
    { OP_BINARY_SHL, OP_INT_SHL, OP_INT_SHL_IMM, 0, 1 },
    // arithmetic shift
    { OP_BINARY_SHR, OP_INT_SHR, OP_INT_SHR_IMM, 0, 1 },

    { OP_BINARY_EQ, OP_INT_EQ, OP_INT_EQ_IMM, 1, 1 },
    { OP_BINARY_NE, OP_INT_NE, OP_INT_NE_IMM, 1, 1 },
    { OP_BINARY_LT, OP_INT_LT, OP_INT_LT_IMM, 0, 1 },
    { OP_BINARY_GT, OP_INT_GT, OP_INT_GT_IMM, 0, 1 },
    { OP_BINARY_LE, OP_INT_LE, OP_INT_LE_IMM, 0, 1 },
    { OP_BINARY_GE, OP_INT_GE, OP_INT_GE_IMM, 0, 1 },
};

static BinaryRule uint_rules[] = {
    { OP_BINARY_ADD, OP_UINT_ADD, OP_UINT_ADD_IMM, 1, 1 },
    { OP_BINARY_SUB, OP_UINT_SUB, OP_UINT_SUB_IMM, 0, 1 },
    { OP_BINARY_MUL, OP_UINT_MUL, OP_UINT_MUL_IMM, 1, 1 },
    { OP_BINARY_DIV, OP_UINT_DIV, OP_UINT_DIV_IMM, 0, 1 },
    { OP_BINARY_MOD, OP_UINT_MOD, OP_UINT_MOD_IMM, 0, 1 },

    { OP_BINARY_AND, OP_UINT_AND, OP_UINT_AND_IMM, 1, 1 },
    { OP_BINARY_OR, OP_UINT_OR, OP_UINT_OR_IMM, 1, 1 },
    { OP_BINARY_XOR, OP_UINT_XOR, OP_UINT_XOR_IMM, 1, 1 },
    { OP_BINARY_SHL, OP_UINT_SHL, OP_UINT_SHL_IMM, 0, 1 },
     // logical shift
    { OP_BINARY_SHR, OP_UINT_SHR, OP_UINT_SHR_IMM, 0, 1 },

    { OP_BINARY_EQ, OP_INT_EQ, OP_UINT_EQ_IMM, 1, 1 },
    { OP_BINARY_NE, OP_INT_NE, OP_UINT_NE_IMM, 1, 1 },
    { OP_BINARY_LT, OP_UINT_LT, OP_UINT_LT_IMM, 0, 1 },
    { OP_BINARY_LE, OP_UINT_LE, OP_UINT_LE_IMM, 0, 1 },
    { OP_BINARY_GT, OP_UINT_GT, OP_UINT_GT_IMM, 0, 1 },
    { OP_BINARY_GE, OP_UINT_GE, OP_UINT_GE_IMM, 0, 1 },
};

static BinaryRule float_rules[] = {
    { OP_BINARY_ADD, OP_FLOAT_ADD, 0, 1, 0 },
    { OP_BINARY_SUB, OP_FLOAT_SUB, 0, 0, 0 },
    { OP_BINARY_MUL, OP_FLOAT_MUL, 0, 1, 0 },
    { OP_BINARY_DIV, OP_FLOAT_DIV, 0, 0, 0 },
    { OP_BINARY_MOD, OP_FLOAT_MOD, 0, 0, 0 },
    { OP_BINARY_NE, OP_FLOAT_NE, 0, 0, 0 },
    { OP_BINARY_LT, OP_FLOAT_LT, 0, 0, 0 },
    { OP_BINARY_EQ, OP_FLOAT_EQ, 0, 0, 0 },
    { OP_BINARY_LE, OP_FLOAT_LE, 0, 0, 0 },
    { OP_BINARY_GT, OP_FLOAT_GT, 0, 0, 0 },
    { OP_BINARY_GE, OP_FLOAT_GE, 0, 0, 0 },
};

static BinaryRule optional_rules[] = {
    { OP_BINARY_EQ, OP_REF_EQ, OP_REF_EQ_NULL, 1, 1 },
    { OP_BINARY_NE, OP_REF_NE, OP_REF_NE_NULL, 1, 1 },
};

static BinaryRule bool_rules[] = {
    { OP_BINARY_EQ, OP_INT_EQ, OP_INT_EQ_IMM, 1, 1 },
    { OP_BINARY_NE, OP_INT_NE, OP_INT_NE_IMM, 1, 1 },
};

static BinaryRule num_ops_rules[] = {
    { OP_BINARY_ADD, OP_NUM_ADD, 0, 0, 0},
    { OP_BINARY_SUB, OP_NUM_SUB, 0, 0, 0 },
    { OP_BINARY_MUL, OP_NUM_MUL, 0, 0, 0 },
    { OP_BINARY_DIV, OP_NUM_DIV, 0, 0, 0 },
    { OP_BINARY_MOD, OP_NUM_MOD, 0, 0, 0 },

    { OP_BINARY_AND, OP_NUM_AND, 0, 0, 0 },
    { OP_BINARY_OR, OP_NUM_OR, 0, 0, 0},
    { OP_BINARY_XOR, OP_NUM_XOR, 0, 0, 0 },
    { OP_BINARY_SHL, OP_NUM_SHL, 0, 0, 0 },
    { OP_BINARY_SHR, OP_NUM_SHR, 0, 0, 0 },

    { OP_BINARY_EQ, OP_NUM_EQ, 0, 0, 0 },
    { OP_BINARY_NE, OP_NUM_NE, 0, 0, 0 },
    { OP_BINARY_LT, OP_NUM_LT, 0, 0, 0 },
    { OP_BINARY_GT, OP_NUM_GT, 0, 0, 0 },
    { OP_BINARY_LE, OP_NUM_LE, 0, 0, 0 },
    { OP_BINARY_GE, OP_NUM_GE, 0, 0, 0 },
};

// clang-format on

BinaryRule *find_binary_rule(OpCode ir_op, TypeSpec *ts)
{
    BinaryRule *rules = NULL;
    int num_rules = 0;

    if (type_is_int(ts)) {
        rules = int_rules;
        num_rules = COUNT_OF(int_rules);
    } else if (type_is_uint(ts)) {
        rules = uint_rules;
        num_rules = COUNT_OF(uint_rules);
    } else if (type_is_float(ts)) {
        rules = float_rules;
        num_rules = COUNT_OF(float_rules);
    } else if (type_is_optional(ts)) {
        rules = optional_rules;
        num_rules = COUNT_OF(optional_rules);
    } else if (type_is_bool(ts)) {
        rules = bool_rules;
        num_rules = COUNT_OF(bool_rules);
    } else {
        return NULL;
    }

    for (int i = 0; i < num_rules; i++) {
        if (rules[i].ir_op == ir_op) {
            return (BinaryRule *)&rules[i];
        }
    }

    return NULL;
}

typedef struct _LowerConstRule {
    OpCode imm_op;
    OpCode tag_op;
    OpCode load_op;
    OpCode uimm_op;
} LowerConstRule;

static KlrValue *lower_set_op_only(KlrConst *c, KlrInsn *insn, OpCode op)
{
    insn->code = op;
    return NULL;
}

static OpCode get_const_op(KlrConst *c, LowerConstRule *R)
{
    OpCode op = OP_UNREACHABLE;

    switch (c->which) {
        case CONST_NONE: {
            op = R->tag_op;
            c->spec_tag = TAG_NONE;
            break;
        }

        case CONST_INT: {
            int64_t imm = c->ival;
            if (R->imm_op == OP_LOAD_INT_IMM) {
                if (imm >= INT12_MIN && imm <= INT12_MAX) {
                    op = R->imm_op;
                } else {
                    op = R->load_op;
                }
            } else {
                if (imm >= INT16_MIN && imm <= INT16_MAX) {
                    op = R->imm_op;
                } else {
                    op = R->load_op;
                }
            }
            break;
        }

        case CONST_UINT: {
            uint64_t uimm = (uint64_t)c->ival;
            if (R->imm_op == OP_LOAD_INT_IMM) {
                if (uimm <= UINT12_MAX) {
                    op = R->uimm_op;
                } else {
                    op = R->load_op;
                }
            } else {
                if (uimm <= UINT16_MAX) {
                    op = R->uimm_op;
                } else {
                    op = R->load_op;
                }
            }
            break;
        }

        case CONST_FLT:
        case CONST_BFLT16: {
            double v = c->fval;
            if (v == 0.0) {
                op = R->tag_op;
                c->spec_tag = signbit(v) ? TAG_FLOAT_NEG_ZERO : TAG_FLOAT_POS_ZERO;
            } else if (isnan(v)) {
                op = R->tag_op;
                c->spec_tag = TAG_FLOAT_NAN;
            } else if (isinf(v)) {
                op = R->tag_op;
                c->spec_tag = signbit(v) ? TAG_FLOAT_NEG_INF : TAG_FLOAT_POS_INF;
            } else {
                op = R->load_op;
            }
            break;
        }

        case CONST_BOOL: {
            op = R->tag_op;
            c->spec_tag = c->bval ? TAG_BOOL_TRUE : TAG_BOOL_FALSE;
            break;
        }

        case CONST_STR:
        case CONST_BYTES:
        case CONST_TUPLE:
        case CONST_RANGE:
        case CONST_SLICE: {
            /* Object constants live in the module const pool and are loaded
             * by OP_LOADK, never by an immediate form. A bytes constant is a
             * read-only template: irgen wraps every read in a
             * `bytes.from_bytes` copy (`b""` is shared and needs none). */
            op = R->load_op;
            break;
        }

        default: {
            UNREACHABLE();
            break;
        }
    }
    return op;
}

static KlrValue *lower_const(KlrInsn *at, KlrConst *c)
{
    KlrBuilder bldr;
    klr_builder_before(&bldr, at);

    LowerConstRule R = { OP_LOAD_INT_IMM, OP_LOAD_TAG, OP_LOADK, OP_LOAD_UINT_IMM };
    OpCode op = get_const_op(c, &R);
    KlrValue *local = klr_build_local(&bldr, c->ts, "");
    klr_build_load(&bldr, local, (KlrValue *)c, op);
    return local;
}

static int is_function_symbol(KlrValue *val) { return klr_is_func(val) || klr_is_extfunc(val); }

static TypeSpec *function_proto(KlrValue *val)
{
    TypeSpec *proto = klr_is_func(val) ? ((KlrFunc *)val)->proto : ((KlrExtFunc *)val)->proto;
    if (!proto || !type_is_proto(proto)) {
        panic("function '%s' has no function type", val->name);
    }
    return proto;
}

static KlrValue *lower_function_value(KlrInsn *at, KlrValue *val)
{
    KlrBuilder bldr;
    klr_builder_before(&bldr, at);
    KlrValue *local = klr_build_local(&bldr, function_proto(val), "");
    klr_build_load_func(&bldr, local, val);
    return local;
}

static int is_type_symbol(KlrValue *val)
{
    return val->kind == KLR_VALUE_KLASS || val->kind == KLR_VALUE_EXT_KLASS;
}

static KlrValue *lower_type_value(KlrInsn *at, KlrValue *val)
{
    KlrBuilder bldr;
    klr_builder_before(&bldr, at);
    /* A class symbol's ->ts is the class itself (its instance type), not the metatype.
     * The materialized value is a `type` value, so the local must carry the metatype:
     * as operand 0 of a compare, the class's own ts (e.g. int) would pick an int rule
     * and emit OP_INT_EQ on a TypeObject. Mirrors lower_function_value using the proto
     * rather than the function's return type.
     */
    KlrValue *local = klr_build_local(&bldr, type_type_spec(), "");
    klr_build_load_type(&bldr, local, val);
    return local;
}

static void isel_lower_num_ops(KlrInsn *insn)
{
    KlrValue *lhs = insn_oper_value(insn, 0);
    KlrValue *rhs = insn_oper_value(insn, 1);

    int c1 = klr_is_const(lhs);
    int c2 = klr_is_const(rhs);

    if (c1) {
        KlrValue *local = lower_const(insn, (KlrConst *)lhs);
        set_operand_at(insn, 0, local);
    }

    if (c2) {
        KlrValue *local = lower_const(insn, (KlrConst *)rhs);
        set_operand_at(insn, 1, local);
    }

    BinaryRule *rules = num_ops_rules;
    int num_rules = COUNT_OF(num_ops_rules);
    for (int i = 0; i < num_rules; i++) {
        if (rules[i].ir_op == insn->code) {
            insn->code = rules[i].reg_op;
            return;
        }
    }

    UNREACHABLE();
}

static void isel_lower_binary(KlrInsn *insn)
{
    KlrValue *lhs = insn_oper_value(insn, 0);
    KlrValue *rhs = insn_oper_value(insn, 1);

    /* SSA renaming may feed a function/class symbol into a comparison (e.g. the
     * nil check of a shadow var). Materialize it into a local carrying its value
     * type (proto / klass) before the rule lookup: it has no register of its own,
     * and a function's ->ts is its return type, which would pick an int rule. */
    if (klr_is_sym_const(lhs)) {
        KlrValue *local;
        if (is_function_symbol(lhs)) {
            local = lower_function_value(insn, lhs);
        } else {
            local = lower_type_value(insn, lhs);
        }
        set_operand_at(insn, 0, local);
        lhs = local;
    }
    if (klr_is_sym_const(rhs)) {
        KlrValue *local;
        if (is_function_symbol(rhs)) {
            local = lower_function_value(insn, rhs);
        } else {
            local = lower_type_value(insn, rhs);
        }
        set_operand_at(insn, 1, local);
        rhs = local;
    }

    BinaryRule *R = find_binary_rule(insn->code, insn_oper_ts(insn, 0));
    if (R == NULL) {
        isel_lower_num_ops(insn);
        return;
    }

    int c1 = klr_is_const(lhs);
    int c2 = klr_is_const(rhs);

    // an inlined insn whose folding overflows is left to the runtime, so both sides may be
    // constant; an invalid constant shift count or an integer divisor 0 or -1 must take the reg
    // form to be checked at runtime
    int no_imm = 0;
    if (c2 && (insn->code == OP_BINARY_SHL || insn->code == OP_BINARY_SHR)) {
        KlrConst *rc = (KlrConst *)rhs;
        no_imm = (rc->which == CONST_INT && (int64_t)rc->ival < 0) || (uint64_t)rc->ival >= 64;
    }
    if (c2 && (insn->code == OP_BINARY_DIV || insn->code == OP_BINARY_MOD)) {
        KlrConst *rc = (KlrConst *)rhs;
        no_imm = (rc->which == CONST_INT || rc->which == CONST_UINT) &&
                 (rc->ival == 0 || (rc->which == CONST_INT && (int64_t)rc->ival == -1));
    }

    if (c1 && c2) {
        ASSERT(insn->flags & KLR_INSN_FLAGS_INLINED);
        KlrValue *v = lower_const(insn, (KlrConst *)lhs);
        set_operand_at(insn, 0, v);
        lhs = v;
        c1 = 0;
    }

    // commutative swap: imm op reg -> reg op imm
    if (R->commutative && c1 && !c2) {
        KlrValue *tmp = lhs;
        lhs = rhs;
        rhs = tmp;
        set_operand_at(insn, 0, lhs);
        set_operand_at(insn, 1, rhs);
        c1 = 0;
        c2 = 1;
    }

    // reg op imm
    if (c2) {
        KlrConst *rc = (KlrConst *)rhs;

        if (R->allow_imm && !no_imm) {
            if (rc->which == CONST_BOOL) {
                // special case for bool: always use imm form, no need to materialize
                insn->code = R->imm_op;
                return;
            }

            if (rc->which == CONST_NONE) {
                // special case for none: always use imm form, no need to materialize
                insn->code = R->imm_op;
                return;
            }

            // 8-bit fast path (only applies to int/uint rules)
            // float never enters this block because float rules set allow_imm =
            // 0 reg op imm
            ASSERT(rc->which == CONST_INT || rc->which == CONST_UINT);

            if (rc->which == CONST_INT) {
                int64_t imm = rc->ival;
                if (imm >= INT8_MIN && imm <= INT8_MAX) {
                    insn->code = R->imm_op;
                    return;
                }
            } else {
                uint64_t uimm = (uint64_t)rc->ival;
                if (uimm <= UINT8_MAX) {
                    insn->code = R->imm_op;
                    return;
                }
            }
        }

        // imm too large → materialize
        // - large int/uint comes here because it doesn't fit in the imm field
        // - float always comes here because float rules have allow_imm = 0
        // reg op reg
        KlrValue *v = lower_const(insn, rc);
        insn->code = R->reg_op;
        set_operand_at(insn, 1, v);
        return;
    }

    // imm op reg
    if (c1) {
        // normalize cannot swap ops, for example OP_BINARY_SUB
        KlrConst *rc = (KlrConst *)lhs;
        KlrValue *v = lower_const(insn, rc);
        insn->code = R->reg_op;
        set_operand_at(insn, 0, v);
        return;
    }

    // reg op reg
    insn->code = R->reg_op;
}

static inline int isel_is_binary(OpCode op) { return (op >= OP_BINARY_ADD && op <= OP_BINARY_GE); }

static KlrValue *lower_push_const(KlrConst *c, KlrInsn *insn, OpCode op)
{
    KlrBuilder bldr;
    klr_builder_before(&bldr, insn);
    return (KlrValue *)klr_build_push(&bldr, (KlrValue *)c, op);
}

static inline int allow_fixedslot(KlrInsn *insn)
{
    if (insn->use_count != 1) return 0;

    /*
     * Debug profile: a named local must keep its dedicated register so the
     * debugger can read it by name (issue 168). Pinning it to a call slot
     * would drop it from the name table and let later calls clobber it;
     * fall through to the anonymous-copy path instead.
     */
    if (simple_ra_enabled() && klr_is_local((KlrValue *)insn)) {
        char *name = ((KlrValue *)insn)->name;
        if (name && name[0]) return 0;
    }

    // if (insn->code >= OP_NUM_ADD && insn->code <= OP_NUM_GE) {
    //     return 0;
    // }
    return 1;
}

// Does `insn` overwrite the call slot `pos`? Calls, build_tuple and print lower
// their operands into the fixed call slots 0..n-1 (see lower_call_argument()), so
// a value pinned to such a slot before them is overwritten. A call is treated as
// overwriting every slot (conservative). build_tuple and print write exactly n
// slots: do_isel() lowers the calls first, so they are usually not lowered yet
// (n is num_opers, as for max_call_args); once lowered, n is num_args.
static int clobbers_call_slot(KlrInsn *insn, int pos)
{
    if (klr_is_call((KlrValue *)insn) || insn->code == OP_TAIL_CALL) return 1;
    if (insn->code == OP_BUILD_TUPLE || insn->code == OP_PRINT) {
        int n = insn->num_args ? insn->num_args : insn->num_opers;
        return pos < n;
    }
    return 0;
}

// Lower a single call argument into a fixed call-slot.
// 'pos' is the slot index counted from the end of the frame.
static void lower_call_argument(KlrInsn *insn, KlrValue *arg, int pos)
{
    if (is_function_symbol(arg)) {
        KlrBuilder bldr;
        klr_builder_before(&bldr, insn);
        KlrValue *local = klr_build_local_var(&bldr, function_proto(arg), "");
        ((KlrInsn *)local)->fixedslot = 1;
        ((KlrInsn *)local)->slotindex = pos;
        klr_build_load_func(&bldr, local, arg);
        return;
    }

    // A class used as a value (e.g. ioc_get(Counter)): load its type object.
    if (arg->kind == KLR_VALUE_KLASS || arg->kind == KLR_VALUE_EXT_KLASS) {
        KlrBuilder bldr;
        klr_builder_before(&bldr, insn);
        KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
        ((KlrInsn *)local)->fixedslot = 1;
        ((KlrInsn *)local)->slotindex = pos;
        klr_build_load_type(&bldr, local, arg);
        return;
    }

    // Parameters are handled separately (ABI-specific).
    if (klr_is_param(arg)) {
        KlrBuilder bldr;
        klr_builder_before(&bldr, insn);

        KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
        KlrInsn *_insn = (KlrInsn *)local;

        _insn->fixedslot = 1;   // mark as fixed slot
        _insn->slotindex = pos; // assign slot index

        klr_build_move(&bldr, local, arg); // copy original value
        return;
    }

    // Constants require a dedicated lowering path.
    if (klr_is_const(arg)) {
        KlrBuilder bldr;
        klr_builder_before(&bldr, insn);

        KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
        KlrInsn *_insn = (KlrInsn *)local;

        _insn->fixedslot = 1;   // mark as fixed slot
        _insn->slotindex = pos; // assign slot index

        LowerConstRule R = { OP_LOAD_INT_IMM, OP_LOAD_TAG, OP_LOADK, OP_LOAD_UINT_IMM };
        OpCode op = get_const_op((KlrConst *)arg, &R);
        klr_build_load(&bldr, local, arg, op);
        return;
    }

    ASSERT(arg->kind == KLR_VALUE_INSN);

    // arg op and call op are not in the same bb

    KlrInsn *def = (KlrInsn *)arg;
    if (def->bb != insn->bb) {
        KlrBuilder bldr;
        klr_builder_before(&bldr, insn);

        KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
        KlrInsn *_insn = (KlrInsn *)local;

        _insn->fixedslot = 1;   // mark as fixed slot
        _insn->slotindex = pos; // assign slot index

        klr_build_move(&bldr, local, arg); // copy original value
        return;
    }

    KlrInsn *next = insn_next(def, insn->bb);
    while (next && next != insn) {
        if (clobbers_call_slot(next, pos)) {
            // Calls (and build_tuple / print, which use the same slots) in the same bb
            // require spilling to avoid clobbering live values, e.g. `f(_fd, bs[1:n])`:
            // the `@slice` operands of `bs[1:n]` would overwrite `_fd` in slot 0.
            // This is a conservative heuristic that may introduce some unnecessary spills,
            // but it keeps the implementation simple and correct.
            KlrBuilder bldr;
            klr_builder_before(&bldr, insn);

            KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
            KlrInsn *_insn = (KlrInsn *)local;

            _insn->fixedslot = 1;   // mark as fixed slot
            _insn->slotindex = pos; // assign slot index

            klr_build_move(&bldr, local, arg); // copy original value
            return;
        }
        next = insn_next(next, insn->bb);
    }

    // Generic SSA value: force it into a fixed call-slot.
    // If the value has a single use, reuse the defining instruction.

    if (allow_fixedslot((KlrInsn *)arg)) {
        KlrInsn *_insn = (KlrInsn *)arg;
        _insn->fixedslot = 1;   // mark as fixed slot
        _insn->slotindex = pos; // assign slot index
        return;
    }

    // Multiple uses: create a dedicated local and move into it.
    KlrBuilder bldr;
    klr_builder_before(&bldr, insn);

    KlrValue *local = klr_build_local_var(&bldr, arg->ts, "");
    KlrInsn *_insn = (KlrInsn *)local;

    _insn->fixedslot = 1;   // mark as fixed slot
    _insn->slotindex = pos; // assign slot index

    klr_build_move(&bldr, local, arg); // copy original value
}

static int insn_reads(KlrInsn *insn, KlrValue *val)
{
    KlrValue *_val;
    insn_oper_value_foreach(_val, insn) {
        if (_val == val) return 1;
    }
    return 0;
}

/*
 * Can the argument `src` be computed straight into the slot of `param`?
 * Then `param` is overwritten where `src` is defined, so nothing may read
 * `param` after that: neither a later insn nor another argument of the call.
 */
static int allow_tailcall_fixslot(KlrValue *param, KlrValue *src, KlrInsn *call)
{
    if (!klr_is_insn(src) || klr_is_local(src) || klr_is_phi(src)) return 0;

    KlrInsn *def = (KlrInsn *)src;
    if (def->use_count != 1 || def->fixedslot || def->bb != call->bb) return 0;

    KlrInsn *next = insn_next(def, call->bb);
    while (next && next != call) {
        if (insn_reads(next, param)) return 0;
        next = insn_next(next, call->bb);
    }

    return !insn_reads(call, param);
}

static void lower_tailcall_move(KlrValue *dst, KlrValue *src, KlrBuilder *bldr)
{
    if (!klr_is_const(src)) {
        klr_build_move(bldr, dst, src);
        return;
    }

    KlrConst *c = (KlrConst *)src;
    LowerConstRule R = { OP_LOAD_INT_IMM, OP_LOAD_TAG, OP_LOADK, OP_LOAD_UINT_IMM };
    OpCode op = get_const_op(c, &R);
    klr_build_load(bldr, dst, src, op);
}

/*
 * A self tail call assigns its arguments to the parameters in parallel:
 * (p0, .., pn-1) <- (s0, .., sn-1), where a source may be another parameter,
 * e.g. `return f(a - 1, e, d, c, b)` has the cycles (b e) and (c d).
 * A move pi <- si is emitted only when no pending move still reads pi; when only
 * cycles are left, one parameter is saved to a temporary to break the cycle.
 */
static void lower_tailcall_params(KlrInsn *call, KlrValue **srcs, int n, KlrFunc *fn)
{
    KlrBuilder bldr;
    klr_builder_before(&bldr, call);

    int pending = 0;
    for (int i = 0; i < n; i++) {
        KlrValue *param = vector_get(&fn->params, i);
        if (srcs[i] == param) {
            srcs[i] = NULL;
        } else if (allow_tailcall_fixslot(param, srcs[i], call)) {
            KlrInsn *def = (KlrInsn *)srcs[i];
            def->fixedslot = 2;
            def->slotindex = i;
            srcs[i] = NULL;
        } else {
            pending++;
        }
    }

    while (pending > 0) {
        int progress = 0;
        for (int i = 0; i < n; i++) {
            if (!srcs[i]) continue;
            KlrValue *param = vector_get(&fn->params, i);
            int blocked = 0;
            for (int j = 0; j < n; j++) {
                if (j != i && srcs[j] == param) {
                    blocked = 1;
                    break;
                }
            }
            if (blocked) continue;
            lower_tailcall_move(param, srcs[i], &bldr);
            srcs[i] = NULL;
            pending--;
            progress = 1;
        }

        if (progress) continue;

        // only cycles of parameters are left: save one parameter to a temporary
        for (int i = 0; i < n; i++) {
            if (!srcs[i]) continue;
            KlrValue *param = vector_get(&fn->params, i);
            KlrValue *tmp = klr_build_local_var(&bldr, param->ts, "");
            klr_build_move(&bldr, tmp, param);
            for (int j = 0; j < n; j++) {
                if (srcs[j] == param) srcs[j] = tmp;
            }
            break;
        }
    }
}

static void lower_tailcall_extra_argument(KlrValue *arg, int index, KlrFunc *fn,
                                          KlrInsn **last_local)
{
    KlrBuilder bldr;

    if (*last_local) {
        klr_builder_at(&bldr, *last_local);
    } else {
        KlrBasicBlock *bb = first_basic_block(fn);
        klr_builder_head(&bldr, bb);
    }

    KlrValue *local = klr_build_local(&bldr, arg->ts, "");
    lower_tailcall_move(local, arg, &bldr);
    *last_local = (KlrInsn *)local;
    log_info(
        "tailcall arguments are more than parameters, argument %d will be moved "
        "to a local variable",
        index);
}

/*
 * `%v = call ..; ret %v`: the call is in tail position, so its frame can replace
 * the caller's. The `ret` is erased.
 */
static int is_tailcall(KlrInsn *insn)
{
    KlrBasicBlock *bb = insn->bb;
    KlrInsn *next = insn_next(insn, bb);
    if (!next || next->code != OP_RET) return 0;

    KlrValue *val = insn_oper_value(next, 0);
    if (val != (KlrValue *)insn) return 0;

    ASSERT(insn_last(bb) == next);
    klr_erase_insn(next);
    return 1;
}

static void isel_lower_call(KlrInsn *insn, KlrFunc *fn)
{
    KlrValue *fn_val = insn_oper_value(insn, 0);
    int tail = tail_call_enabled() && is_tailcall(insn);

    if (tail && fn_val == (KlrValue *)fn) {
        fn->has_tailcall = 1;
        KlrInsn *last_local = NULL;
        int nargs = insn->num_opers;
        int nparams = vector_size(&fn->params);
        KlrValue *srcs[nargs];
        int nsrcs = 0;
        for (int i = 1; i < nargs; i++) {
            KlrValue *arg = insn_oper_value(insn, i);
            if (is_function_symbol(arg)) {
                arg = lower_function_value(insn, arg);
                set_operand_at(insn, i, arg);
            }
            if (i - 1 < nparams) {
                srcs[nsrcs++] = arg;
            } else {
                lower_tailcall_extra_argument(arg, i - 1, fn, &last_local);
            }
        }
        lower_tailcall_params(insn, srcs, nsrcs, fn);

        for (int i = 1; i < nargs; i++) {
            clear_operand_at(insn, i);
        }

        insn->code = OP_TAIL_CALL;
        insn->num_opers = 1;
        insn->num_args = nargs - 1;
        ASSERT(insn->num_args >= 0);
        return;
    }

    int nargs = insn->num_opers;
    for (int i = 1; i < nargs; i++) {
        KlrValue *arg = insn_oper_value(insn, i);
        lower_call_argument(insn, arg, i - 1);
    }

    for (int i = 1; i < nargs; i++) {
        clear_operand_at(insn, i);
    }

    // a tail call to another function passes its arguments as a call does;
    // the VM moves them to the start of the reused frame
    insn->code = tail ? OP_TAIL_CALL : OP_CALL;
    insn->num_opers = 1;
    insn->num_args = nargs - 1;
    ASSERT(insn->num_args >= 0);
}

static void isel_lower_print(KlrInsn *insn)
{
    KlrValue *fn = insn_oper_value(insn, 0);

    int nargs = insn->num_opers;
    for (int i = 0; i < nargs; i++) {
        KlrValue *arg = insn_oper_value(insn, i);
        lower_call_argument(insn, arg, i);
    }

    for (int i = 0; i < nargs; i++) {
        clear_operand_at(insn, i);
    }

    insn->num_opers = 0;
    insn->num_args = nargs;
    ASSERT(insn->num_args == 4);
}

static void isel_lower_ret(KlrInsn *insn)
{
    KlrValue *ret = insn_oper_value(insn, 0);
    if (is_function_symbol(ret)) {
        ret = lower_function_value(insn, ret);
        set_operand_at(insn, 0, ret);
    }

    if (is_type_symbol(ret)) {
        ret = lower_type_value(insn, ret);
        set_operand_at(insn, 0, ret);
    }

    ASSERT(klr_is_insn(ret) || klr_is_param(ret) || klr_is_const(ret));

    if (!klr_is_const(ret)) return;

    KlrConst *c = (KlrConst *)ret;
    LowerConstRule R = { OP_RET_INT_IMM, OP_RET_TAG, OP_RET_CONST, OP_RET_UINT_IMM };
    OpCode op = get_const_op(c, &R);
    insn->code = op;
}

static void isel_lower_move(KlrInsn *insn)
{
    KlrValue *dst = insn_oper_value(insn, 0);
    KlrValue *src = insn_oper_value(insn, 1);
    ASSERT(klr_is_local(dst) || klr_is_param(dst));
    if (is_function_symbol(src)) {
        insn->code = OP_LOAD_FUNC;
        return;
    }

    if (is_type_symbol(src)) {
        insn->code = OP_LOAD_TYPE;
        return;
    }

    ASSERT(klr_is_insn(src) || klr_is_param(src) || klr_is_const(src));

    if (!klr_is_const(src)) return;

    KlrConst *c = (KlrConst *)src;
    LowerConstRule R = { OP_LOAD_INT_IMM, OP_LOAD_TAG, OP_LOADK, OP_LOAD_UINT_IMM };
    OpCode op = get_const_op(c, &R);
    insn->code = op;
}

static int int_need_cast(TypeSpec *dst, TypeSpec *src)
{
    int src_sign = src->int_flt_info.sign;
    int dst_sign = dst->int_flt_info.sign;
    int src_width = src->int_flt_info.width;
    int dst_width = dst->int_flt_info.width;

    ASSERT(dst->kind == TYPE_INT && src->kind == TYPE_INT);

    log_info("[isel] src=%s%d → dst=%s%d", src_sign ? "int" : "uint", src_width * 8,
             dst_sign ? "int" : "uint", dst_width * 8);

    if (dst_sign == src_sign && dst_width >= src_width) {
        log_info("[isel] int, no cast needed: same sign and dst is wider or equal");
        return 0;
    }

    if (dst_sign == 1 && src_sign == 0 && dst_width > src_width) {
        log_info(
            "[isel] int, no cast needed: src is unsigned, dst is signed and wider "
            "(zero-extended)");
        return 0;
    }

    log_info("[isel] int, cast needed");
    return 1;
}

static int encode_int_cast_flag(TypeSpec *dst, TypeSpec *src)
{
    int flag = 0;
    int mode = int_cast_mode();

    ASSERT(dst->kind == TYPE_INT);
    ASSERT(src->kind == TYPE_INT || src->kind == TYPE_FLOAT || src->kind == TYPE_BFLOAT16);

    // 1,2,4,8 → 0,1,2,3
    int dst_width = __builtin_ctz(dst->int_flt_info.width);

    // 0=i, 1=u
    int dst_sign = dst->int_flt_info.sign;
    dst_sign = dst_sign ? 0 : 1;

    int ti = 0b1000 + (dst_sign << 2) + dst_width;
    flag |= ti << 2;
    flag |= mode;

    log_info("[isel] encode_int_cast_flag: 0x%x (src=%s%d → dst=%s%d)", flag,
             src->int_flt_info.sign ? "int" : "uint", src->int_flt_info.width * 8,
             dst_sign ? "int" : "uint", dst_width * 8);

    return flag;
}

/* bfloat16 has its own kind but width 2 like float16: the cast logic must treat both as
 * floating types, and dispatch the target encoding by kind, never derive it from the width. */
static int is_flt_kind(TypeSpec *ts)
{
    return ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16;
}

/* destination type-info (dst_ti) encoding, see OP_FLOAT_CAST / OP_INT_TO_FLOAT in
 * opcode_list.h and TAG_FLOAT16..TAG_BFLOAT16 in runtime/object.h */
static int float_ti(TypeSpec *ts)
{
    if (ts->kind == TYPE_BFLOAT16) return 0b010100; // bf16
    if (ts->int_flt_info.width == 2) return 0b010001; // f16
    if (ts->int_flt_info.width == 4) return 0b010010; // f32
    return 0b010011; // f64
}

static int float_need_cast(TypeSpec *dst, TypeSpec *src)
{
    int src_width = src->int_flt_info.width;
    int dst_width = dst->int_flt_info.width;

    ASSERT(is_flt_kind(dst) && is_flt_kind(src));

    log_info("[isel] float cast check: src_width=%d dst_width=%d", src_width, dst_width);

    // identity: same kind and width
    if (dst->kind == src->kind && dst_width == src_width) {
        log_info("[isel] float, no cast needed: same type");
        return 0;
    }

    // widening into a wider IEEE float (f16/bf16/f32 -> f32/f64) is exact: no cast
    if (dst->kind == TYPE_FLOAT && dst_width > src_width) {
        log_info("[isel] float, no cast needed: widening");
        return 0;
    }

    // narrowing, or f16 <-> bf16 (same width, different layout): cast needed
    log_info("[isel] float, cast needed: type differs");
    return 1;
}

static int encode_float_cast_flag(TypeSpec *dst, TypeSpec *src)
{
    int flag = 0;
    int mode = float_cast_mode();

    ASSERT(is_flt_kind(dst));
    ASSERT(is_flt_kind(src) || src->kind == TYPE_INT);

    int ti = float_ti(dst);
    flag |= ti << 2;
    flag |= mode;

    log_info("[isel] encode_float_cast_flag: 0x%x (dst_ti=0x%x, mode=%d)", flag, ti, mode);

    return flag;
}

/*
 * Issue #26: a `cast T -> trait` whose sole use is `ret` is the return path of an
 * erased generic body. Only those are converted to OP_DYNAMIC_CAST; a cast with
 * any other use keeps the old behaviour, so non-return paths are untouched.
 */
static int isel_cast_sole_use_is_ret(KlrInsn *insn)
{
    if (insn->use_count != 1) return 0;

    KlrUse *use = use_first((KlrValue *)insn);
    if (!use) return 0;
    if (use->is_def) return 0;

    KlrInsn *user = use->insn;
    if (!user) return 0;
    return user->code == OP_RET;
}

static void isel_lower_cast(KlrInsn *insn)
{
    KlrValue *src = insn_oper_value(insn, 0);

    /*
     * SSA renaming may feed a function/class symbol into the unwrap cast a
     * shadow-var load emitted: SCCP keeps nil-unwrap casts intact
     * (replace_uses_except_nil_unwrap), so the cast survives into SSA where
     * renaming can replace its operand with the symbol itself. The symbol is
     * never nil, so the cast only materializes it (same type) or boxes it into
     * any, the same representation a call argument slot uses.
     */
    if (is_function_symbol(src) || is_type_symbol(src)) {
        TypeSpec *val_ts;
        if (is_function_symbol(src)) {
            val_ts = function_proto(src);
        } else {
            val_ts = src->ts;
        }
        if (type_spec_equal_exact(val_ts, insn->ts) || type_is_any(insn->ts)) {
            KlrBuilder bldr;
            klr_builder_before(&bldr, insn);
            KlrValue *local = klr_build_local(&bldr, insn->ts, "");
            if (is_function_symbol(src)) {
                klr_build_load_func(&bldr, local, src);
            } else {
                klr_build_load_type(&bldr, local, src);
            }
            KlrInsn *local_insn = (KlrInsn *)local;
            local_insn->fixedslot = insn->fixedslot;
            local_insn->slotindex = insn->slotindex;
            replace_all_uses_with(local, (KlrValue *)insn);
            klr_erase_insn(insn);
            return;
        }
    }

    ASSERT(klr_is_insn(src) || klr_is_param(src) || klr_is_const(src));
    TypeSpec *dst_ts = insn->ts;
    TypeSpec *src_ts = src->ts;

    if (dst_ts->kind == TYPE_INT && src_ts->kind == TYPE_INT) {
        if (int_need_cast(dst_ts, src_ts)) {
            insn->code = OP_INT_CAST;
            insn->cast_flag = encode_int_cast_flag(dst_ts, src_ts);
        }
    } else if (is_flt_kind(dst_ts) && is_flt_kind(src_ts)) {
        if (float_need_cast(dst_ts, src_ts)) {
            insn->code = OP_FLOAT_CAST;
            insn->cast_flag = encode_float_cast_flag(dst_ts, src_ts);
        }
    } else if (dst_ts->kind == TYPE_INT && is_flt_kind(src_ts)) {
        insn->code = OP_FLOAT_TO_INT;
        insn->cast_flag = encode_int_cast_flag(dst_ts, src_ts);
    } else if (is_flt_kind(dst_ts) && src_ts->kind == TYPE_INT) {
        insn->code = OP_INT_TO_FLOAT;
        insn->cast_flag = encode_float_cast_flag(dst_ts, src_ts);
    } else if (type_is_optional(src_ts) && !type_is_optional(dst_ts)) {
        insn->code = OP_NIL_CHECK;
        insn->cast_flag = 0;
    } else if (type_is_union(src_ts)) {
        ASSERT(type_is_union_member(src_ts, dst_ts));
        /*
        // union type only allowed in parameter type.

        class Cat {
            pub func name() str { return "cat" }
        }

        class Dog {
            pub func bark() str { return "woof" }
        }

        func narrow_auto(v Cat | Dog) str {
            if v is Cat {
                return v.name()
            } else if v is Dog {
                return v.bark()
            }
            return ""
        }

        func @narrow_auto(%v test_tmp.Cat | test_tmp.Dog) str {
        %bb0(entry):
                %0 = is %v test_tmp.Cat | test_tmp.Dog, test_tmp.Cat
                branch %0 bool, label %bb1, label %bb2

        %bb1(if-then):                                  ;; preds = %bb0
                %1 = cast %v test_tmp.Cat | test_tmp.Dog to test_tmp.Cat [fixedslot = 0(next)]
                %2 = call @Cat:name, nargs=1
                ret %2 str

        %bb2(if-else):                                  ;; preds = %bb0
                %3 = is %v test_tmp.Cat | test_tmp.Dog, test_tmp.Dog
                branch %3 bool, label %bb4, label %bb3

        %bb3(if-end):                                   ;; preds = %bb2
                ret_const '(null)' str

        %bb4(if-then):                                  ;; preds = %bb2
                %4 = cast %v test_tmp.Cat | test_tmp.Dog to test_tmp.Dog [fixedslot = 0(next)]
                %5 = call @Dog:bark, nargs=1
                ret %5 str
        }

        `if v is Cat { v.name() }` will generate `cast` to Cat in if-then-block for type narrowing.
        This is only let type checker pass. And there is no runtime check needed.
        */
        // TODO: why need to generate `cast` here? Can we remove it?
        // union -> member
        // DO NOTHING: keep OP_IR_CAST so cgen will handle it.
    } else if (type_is_generic_var(src_ts)) {
        /*
        func probe[T: ToString](x T, y T) str {
            let s = x.to_str()
            let t ToString = x
            return s + t.to_str()
        }
        func @probe(%x probe:T, %y probe:T) str {
        %bb0(entry):
            %0 = call @std/builtin.ToString:to_str [intf-index = 0], %x probe:T
            %t = local [immutable] std/builtin.ToString
            %1 = cast %x probe:T to std/builtin.ToString
            move %t std/builtin.ToString, %1 std/builtin.ToString
            %2 = call @std/builtin.ToString:to_str [intf-index = 0], %t std/builtin.ToString
            %3 = add %0 str, %2 str
            ret %3 str
        }
        */
        // T -> trait
        // DO NOTHING: keep OP_IR_CAST so cgen will handle it, except on the return
        // path (issue #26): cgen lowers that cast to a plain move, which hands the
        // caller a bare object with no itab. The concrete class is unknown here (one
        // erased body serves every instantiation), so the itable has to be resolved
        // at run time by trait name -> OP_DYNAMIC_CAST.
        // A returned parameter is skipped: the caller already boxed it.
        if (ts_symbol_is_trait(dst_ts) && !klr_is_param(src) &&
            isel_cast_sole_use_is_ret(insn)) {
            insn->code = OP_DYNAMIC_CAST;
        }
    } else if (type_is_klass(src_ts) && type_is_klass(dst_ts)) {
        ASSERT(ts_symbol_is_trait(src_ts) && ts_symbol_is_klass(dst_ts));
        /*
        trait Value {}

        class Integer : Value {
            func int_to_str() str { return "int" }
        }

        class Float : Value {
            func flt_to_str() str { return "float" }
        }

        func narrow_auto(v Value) str {
            if v is Integer {
                return v.int_to_str()
            } else if v is Float {
                return v.flt_to_str()
            }
            return "other"
        }

        func @narrow_auto(%v test_tmp.Value) str {
        %bb0(entry):
                %0 = is %v test_tmp.Value, test_tmp.Integer
                branch %0 bool, label %bb1, label %bb2

        %bb1(if-then):                                  ;; preds = %bb0
                %1 = cast %v test_tmp.Value to test_tmp.Integer        [fixedslot = 0(next)]
                %2 = call @Integer:int_to_str, nargs=1
                ret %2 str

        %bb2(if-else):                                  ;; preds = %bb0
                %3 = is %v test_tmp.Value, test_tmp.Float
                branch %3 bool, label %bb4, label %bb3

        %bb3(if-end):                                   ;; preds = %bb2
                ret_const 'other' str

        %bb4(if-then):                                  ;; preds = %bb2
                %4 = cast %v test_tmp.Value to test_tmp.Float        [fixedslot = 0(next)]
                %5 = call @Float:flt_to_str, nargs=1
                ret %5 str
        }
        */
        // TODO: why need to generate `cast` here? Can we remove it?
        // trait -> class
        // DO NOTHING: keep OP_IR_CAST so cgen will handle it.
    } else if (type_is_any(src_ts) || type_is_any(dst_ts)) {
        // `any` keeps the raw representation, so the value already is a valid `any`;
        // kl_typeof recovers its dynamic type from the native tag.
        // `any?` shares this: irgen casts it to the inner `any`.
        /*
        trait Value {}

        class Integer : Value {
            func int_to_str() str { return "int" }
        }

        class Float : Value {
            func flt_to_str() str { return "float" }
        }

        func narrow_auto() str {
            var v any = Integer()
            if v is Integer {
                return v.int_to_str()
            } else if v is Float {
                return v.flt_to_str()
            }
            return "other"
        }

        func @narrow_auto() str {
        %bb0(entry):
                %0 = new @test_tmp.Integer
                call @Integer:__init__, %0 test_tmp.Integer
                %v = local any
                move %v any, %0 test_tmp.Integer
                %1 = is %v any, test_tmp.Integer
                branch %1 bool, label %bb1, label %bb2

        %bb1(if-then):                                  ;; preds = %bb0
                %2 = cast %v any to test_tmp.Integer
                %3 = call @Integer:int_to_str, %2 test_tmp.Integer
                ret %3 str

        %bb2(if-else):                                  ;; preds = %bb0
                %4 = is %v any, test_tmp.Float
                branch %4 bool, label %bb4, label %bb3

        %bb3(if-end):                                   ;; preds = %bb2
                ret 'other' str

        %bb4(if-then):                                  ;; preds = %bb2
                %5 = cast %v any to test_tmp.Float
                %6 = call @Float:flt_to_str, %5 test_tmp.Float
                ret %6 str
        }
        */
        // TODO: Should be revmoed in cgen stage?
        // any -> class, because it is in if-narrow block, so the type is narrowed to class.
        // DO NOTHING: keep OP_IR_CAST so cgen SHOULD remove it.

        // cgen reads the operand from a register: a constant, e.g. `false` in `x ?? false`
        // with `x` an `any?`, is loaded into one first
        if (klr_is_const(src)) {
            KlrValue *_src = lower_const(insn, (KlrConst *)src);
            set_operand_at(insn, 0, _src);
        }
    } else {
        UNREACHABLE();
    }

    // an inlined numeric cast whose folding overflows keeps its constant operand, it is checked
    // (trap) or wrapped at runtime from a register
    int numeric = insn->code == OP_INT_CAST || insn->code == OP_FLOAT_CAST ||
                  insn->code == OP_FLOAT_TO_INT || insn->code == OP_INT_TO_FLOAT;
    if (numeric && klr_is_const(src)) {
        KlrValue *_src = lower_const(insn, (KlrConst *)src);
        set_operand_at(insn, 0, _src);
    }
}

static inline int is_int_cmp(OpCode op) { return (op >= OP_INT_EQ) && (op <= OP_INT_GE_IMM); }

static OpCode int_cmp_map[] = {
    OP_JMP_INT_EQ, OP_JMP_INT_EQ_IMM, OP_JMP_INT_NE, OP_JMP_INT_NE_IMM,
    OP_JMP_INT_LT, OP_JMP_INT_LT_IMM, OP_JMP_INT_LE, OP_JMP_INT_LE_IMM,
    OP_JMP_INT_GT, OP_JMP_INT_GT_IMM, OP_JMP_INT_GE, OP_JMP_INT_GE_IMM,
};

static inline int is_uint_cmp(OpCode op)
{
    return ((op >= OP_UINT_LT) && (op <= OP_UINT_GE_IMM)) ||
           (op >= OP_INT_EQ && op <= OP_INT_NE_IMM);
}

static OpCode uint_cmp_map[] = {
    OP_JMP_UINT_LT, OP_JMP_UINT_LT_IMM, OP_JMP_UINT_LE, OP_JMP_UINT_LE_IMM,
    OP_JMP_UINT_GT, OP_JMP_UINT_GT_IMM, OP_JMP_UINT_GE, OP_JMP_UINT_GE_IMM,
};

static inline int is_float_cmp(OpCode op) { return (op >= OP_FLOAT_EQ) && (op <= OP_FLOAT_GE); }

static OpCode float_cmp_map[] = {
    OP_JMP_FLOAT_EQ, OP_JMP_FLOAT_NE, OP_JMP_FLOAT_LT,
    OP_JMP_FLOAT_LE, OP_JMP_FLOAT_GT, OP_JMP_FLOAT_GE,
};

static inline int is_ref_cmp(OpCode op) { return (op >= OP_REF_EQ) && (op <= OP_REF_NE_NULL); }

static OpCode ref_cmp_map[] = {
    OP_JMP_REF_EQ,
    OP_JMP_REF_NE,
    OP_JMP_REF_EQ_NULL,
    OP_JMP_REF_NE_NULL,
};

static void isel_lower_jmp_cond(KlrInsn *insn)
{
    KlrBasicBlock *bb = insn->bb;
    KlrInsn *prev = insn_prev(insn, bb);
    if (!prev) return;
    if (prev->bb != bb) return;
    if (prev->use_count != 1) return;
    KlrValue *cond = insn_oper_value(insn, 0);
    if (cond != (KlrValue *)prev) return;

    TypeSpec *ts = prev->ts;
    ASSERT(type_is_bool(ts));

    if (is_int_cmp(prev->code)) {
        KlrValue *lhs = insn_oper_value(prev, 0);
        KlrValue *rhs = insn_oper_value(prev, 1);
        int idx = prev->code - OP_INT_EQ;
        ASSERT(idx >= 0 && idx < COUNT_OF(int_cmp_map));
        insn->code = int_cmp_map[idx];
        set_operand_at(insn, 0, lhs);
        set_operand_at(insn, 1, rhs);
        klr_erase_insn(prev);
        return;
    }

    if (is_uint_cmp(prev->code)) {
        KlrValue *lhs = insn_oper_value(prev, 0);
        KlrValue *rhs = insn_oper_value(prev, 1);

        OpCode op = prev->code;
        if ((op >= OP_UINT_LT) && (op <= OP_UINT_GE_IMM)) {
            int idx = op - OP_UINT_LT;
            ASSERT(idx >= 0 && idx < COUNT_OF(uint_cmp_map));
            insn->code = uint_cmp_map[idx];
        } else if ((op >= OP_INT_EQ) && (op <= OP_INT_NE_IMM)) {
            int idx = op - OP_INT_EQ;
            ASSERT(idx >= 0 && idx < COUNT_OF(int_cmp_map));
            insn->code = int_cmp_map[idx];
        }

        set_operand_at(insn, 0, lhs);
        set_operand_at(insn, 1, rhs);
        klr_erase_insn(prev);
        return;
    }

    if (is_float_cmp(prev->code)) {
        KlrValue *lhs = insn_oper_value(prev, 0);
        KlrValue *rhs = insn_oper_value(prev, 1);
        int idx = prev->code - OP_FLOAT_EQ;
        ASSERT(idx >= 0 && idx < COUNT_OF(float_cmp_map));
        insn->code = float_cmp_map[idx];
        set_operand_at(insn, 0, lhs);
        set_operand_at(insn, 1, rhs);
        klr_erase_insn(prev);
        return;
    }

    if (is_ref_cmp(prev->code)) {
        KlrValue *lhs = insn_oper_value(prev, 0);
        KlrValue *rhs = insn_oper_value(prev, 1);
        int idx = prev->code - OP_REF_EQ;
        ASSERT(idx >= 0 && idx < COUNT_OF(ref_cmp_map));
        insn->code = ref_cmp_map[idx];
        set_operand_at(insn, 0, lhs);
        set_operand_at(insn, 1, rhs);
        klr_erase_insn(prev);
        return;
    }

    if (prev->code == OP_LNOT) {
        KlrValue *val = insn_oper_value(prev, 0);
        KlrValue *true_bb = insn_oper_value(insn, 2);
        KlrValue *false_bb = insn_oper_value(insn, 3);
        set_operand_at(insn, 0, val);
        set_operand_at(insn, 2, false_bb);
        set_operand_at(insn, 3, true_bb);
        // fuse lnot + jmp_cond into a single jmp_cond with inverted condition
        klr_erase_insn(prev);
        return;
    }
}

static void isel_lower_build_tuple(KlrInsn *insn)
{
    int nargs = insn->num_opers;
    for (int i = 0; i < nargs; i++) {
        KlrValue *arg = insn_oper_value(insn, i);
        lower_call_argument(insn, arg, i);
    }

    for (int i = 0; i < nargs; i++) {
        clear_operand_at(insn, i);
    }

    insn->num_opers = 0;
    insn->num_args = nargs;
    ASSERT(insn->num_args >= 0);
}

static void isel_lower_set_field(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *val = insn_oper_value(insn, 2);

    ASSERT(klr_is_insn(obj) || klr_is_param(obj) || klr_is_const(obj));

    if (is_function_symbol(val)) {
        set_operand_at(insn, 2, lower_function_value(insn, val));
    } else if (is_type_symbol(val)) {
        set_operand_at(insn, 2, lower_type_value(insn, val));
    } else if (klr_is_const(val)) {
        KlrValue *_val = lower_const(insn, (KlrConst *)val);
        set_operand_at(insn, 2, _val);
    } else {
        ASSERT(klr_is_insn(val) || klr_is_param(val));
    }
}

static void isel_lower_global_set(KlrInsn *insn)
{
    KlrValue *val = insn_oper_value(insn, 1);

    if (is_function_symbol(val)) {
        set_operand_at(insn, 1, lower_function_value(insn, val));
    } else if (is_type_symbol(val)) {
        set_operand_at(insn, 1, lower_type_value(insn, val));
    } else if (klr_is_const(val)) {
        KlrValue *_val = lower_const(insn, (KlrConst *)val);
        set_operand_at(insn, 1, _val);
    }
}

static void isel_lower_select(KlrInsn *insn)
{
    KlrValue *cond = insn_oper_value(insn, 0);
    KlrValue *true_val = insn_oper_value(insn, 1);
    KlrValue *false_val = insn_oper_value(insn, 2);

    ASSERT(klr_is_insn(cond) || klr_is_param(cond));
    ASSERT(klr_is_insn(true_val) || klr_is_param(true_val) || klr_is_const(true_val));
    ASSERT(klr_is_insn(false_val) || klr_is_param(false_val) || klr_is_const(false_val));

    // the move and move_true below take registers: a const value is loaded first,
    // e.g. `select %b, 1, 0` of b.to_int()
    if (klr_is_const(true_val)) true_val = lower_const(insn, (KlrConst *)true_val);
    if (klr_is_const(false_val)) false_val = lower_const(insn, (KlrConst *)false_val);

    KlrBuilder bldr;
    klr_builder_before(&bldr, insn);
    KlrValue *local = klr_build_local(&bldr, insn->ts, "");
    klr_build_move(&bldr, local, false_val);

    // the local holds the value now: a call slot pinned on the select (the calls are
    // lowered first, e.g. `f(b.to_int())`) moves to it, move_true has no value
    KlrInsn *local_insn = (KlrInsn *)local;
    local_insn->fixedslot = insn->fixedslot;
    local_insn->slotindex = insn->slotindex;
    insn->fixedslot = 0;

    insn->code = OP_MOVE_TRUE;
    insn->ts = NULL;
    set_operand_at(insn, 0, local);
    set_operand_at(insn, 1, cond);
    set_operand_at(insn, 2, true_val);

    replace_all_uses_with(local, (KlrValue *)insn);
}

// Whether a constant index may use the *_IMM opcode form. The imm field is
// read back as a signed 8-bit value by the VM (I_SVAL, vm_ops.h), so a
// CONST_INT must stay within INT8_MIN..INT8_MAX, and a CONST_UINT (never
// negative) within 0..INT8_MAX; everything else is materialized instead.
static int seq_index_fits_imm8(KlrConst *kc)
{
    if (kc->which == CONST_INT) {
        int64_t imm = (int64_t)kc->ival;
        return imm >= INT8_MIN && imm <= INT8_MAX;
    }

    if (kc->which == CONST_UINT) {
        uint64_t uimm = kc->ival;
        return uimm <= INT8_MAX;
    }

    return 0;
}

static void isel_lower_seq_get(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *index = insn_oper_value(insn, 1);

    ASSERT(klr_is_insn(obj) || klr_is_param(obj) || klr_is_const(obj));
    ASSERT(klr_is_insn(index) || klr_is_param(index) || klr_is_const(index));

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }

    if (klr_is_const(index)) {
        KlrConst *kc = (KlrConst *)index;
        if (seq_index_fits_imm8(kc)) {
            insn->code = OP_SEQ_GET_IMM;
        } else {
            // Handle non-integer or out-of-imm8-range constant index
            // by materializing it into a register
            KlrValue *_index = lower_const(insn, (KlrConst *)index);
            set_operand_at(insn, 1, _index);
        }
    }
}

static void isel_lower_seq_set(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *index = insn_oper_value(insn, 1);
    KlrValue *val = insn_oper_value(insn, 2);

    ASSERT(klr_is_insn(obj) || klr_is_param(obj) || klr_is_const(obj));
    ASSERT(klr_is_insn(index) || klr_is_param(index) || klr_is_const(index));
    ASSERT(klr_is_insn(val) || klr_is_param(val) || klr_is_const(val) ||
           is_function_symbol(val) || is_type_symbol(val));

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }

    /* A function or class stored as an item is materialized into a register
     * first, like isel_lower_set_field() does for a field assignment. */
    if (is_function_symbol(val)) {
        set_operand_at(insn, 2, lower_function_value(insn, val));
    } else if (is_type_symbol(val)) {
        set_operand_at(insn, 2, lower_type_value(insn, val));
    } else if (klr_is_const(val)) {
        KlrValue *_val = lower_const(insn, (KlrConst *)val);
        set_operand_at(insn, 2, _val);
    }

    if (klr_is_const(index)) {
        KlrConst *kc = (KlrConst *)index;
        if (seq_index_fits_imm8(kc)) {
            insn->code = OP_SEQ_SET_IMM;
        } else {
            // Handle non-integer or out-of-imm8-range constant index
            // by materializing it into a register
            KlrValue *_index = lower_const(insn, (KlrConst *)index);
            set_operand_at(insn, 1, _index);
        }
    }
}

static void isel_lower_seq_len(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }
}

static void isel_lower_seq_get_slice(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *index = insn_oper_value(insn, 1);

    ASSERT(klr_is_insn(obj) || klr_is_param(obj) || klr_is_const(obj));
    ASSERT(klr_is_insn(index) || klr_is_param(index) || klr_is_const(index));

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }

    if (klr_is_const(index)) {
        KlrValue *_index = lower_const(insn, (KlrConst *)index);
        set_operand_at(insn, 1, _index);
    }
}

static void isel_lower_seq_set_slice(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *index = insn_oper_value(insn, 1);
    KlrValue *val = insn_oper_value(insn, 2);

    ASSERT(klr_is_insn(obj) || klr_is_param(obj) || klr_is_const(obj));
    ASSERT(klr_is_insn(index) || klr_is_param(index) || klr_is_const(index));
    ASSERT(klr_is_insn(val) || klr_is_param(val) || klr_is_const(val));

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }

    if (klr_is_const(index)) {
        KlrValue *_index = lower_const(insn, (KlrConst *)index);
        set_operand_at(insn, 1, _index);
    }

    if (klr_is_const(val)) {
        KlrValue *_val = lower_const(insn, (KlrConst *)val);
        set_operand_at(insn, 2, _val);
    }
}

static void isel_lower_make_intf(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }
}

// `is` / `as` read their operand from a register: const-copy-prop leaves a constant there when
// the operand is an `any` local initialized with one, e.g. `let a any = "s"; a as str`
static void isel_lower_is_as(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }
}

static void isel_lower_str(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }
}

static void isel_lower_contains(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *val = insn_oper_value(insn, 1);

    if (klr_is_const(obj)) {
        KlrValue *_obj = lower_const(insn, (KlrConst *)obj);
        set_operand_at(insn, 0, _obj);
    }

    if (klr_is_const(val)) {
        KlrValue *_val = lower_const(insn, (KlrConst *)val);
        set_operand_at(insn, 1, _val);
    }
}

static void isel_lower_unary_neg(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    ASSERT(!klr_is_const(obj));
    TypeSpec *ty = insn_oper_ts(insn, 0);
    if (ty->kind == TYPE_INT) {
        insn->code = OP_INT_NEG;
    } else if (ty->kind == TYPE_FLOAT) {
        insn->code = OP_FLOAT_NEG;
    } else {
        /* a user class or an erased type parameter: dispatch through __neg__ */
        insn->code = OP_NUM_NEG;
    }
}

static void isel_lower_unary_bit_not(KlrInsn *insn)
{
    KlrValue *obj = insn_oper_value(insn, 0);
    ASSERT(!klr_is_const(obj));
    TypeSpec *ty = insn_oper_ts(insn, 0);
    if (type_is_uint(ty)) {
        insn->code = OP_UINT_NOT;
    } else if (ty->kind == TYPE_INT) {
        insn->code = OP_INT_NOT;
    } else {
        /* a user class or an erased type parameter: dispatch through __bitnot__ */
        insn->code = OP_NUM_NOT;
    }
}

static void do_isel(KlrFunc *fn)
{
    log_info("isel for func '%s'", fn->name);

    int max = 0;
    KlrBasicBlock *bb;

    // get max call arguments
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (insn_is(insn, OP_IR_CALL)) {
                max = MAX(max, insn->num_opers - 1);
            } else if (insn_is(insn, OP_BUILD_TUPLE)) {
                max = MAX(max, insn->num_opers);
            } else if (insn_is(insn, OP_PRINT)) {
                max = MAX(max, insn->num_opers);
            }
        }
    }

    fn->max_call_args = max;

    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach_reverse(insn, bb) {
            if (insn->code != OP_IR_CALL) {
                continue;
            }
            isel_lower_call(insn, fn);
        }
    }

    basic_block_foreach(bb, fn) {
        KlrInsn *insn, *nxt;
        insn_foreach_safe(insn, nxt, bb) {
            if (isel_is_binary(insn->code)) {
                isel_lower_binary(insn);
                continue;
            }

            switch (insn->code) {
                case OP_RET: {
                    isel_lower_ret(insn);
                    break;
                }

                case OP_MOVE: {
                    isel_lower_move(insn);
                    break;
                }

                case OP_IR_CAST: {
                    isel_lower_cast(insn);
                    break;
                }

                case OP_IR_JMP_COND: {
                    if (fusion_enabled()) {
                        isel_lower_jmp_cond(insn);
                    }
                    break;
                }

                case OP_BUILD_TUPLE: {
                    isel_lower_build_tuple(insn);
                    break;
                }

                case OP_SET_FIELD: {
                    isel_lower_set_field(insn);
                    break;
                }

                case OP_GLOBAL_SET: {
                    isel_lower_global_set(insn);
                    break;
                }

                case OP_IR_SELECT: {
                    isel_lower_select(insn);
                    break;
                }

                case OP_SEQ_GET: {
                    isel_lower_seq_get(insn);
                    break;
                }

                case OP_SEQ_SET: {
                    isel_lower_seq_set(insn);
                    break;
                }

                case OP_LEN:
                case OP_HASH: {
                    // a const operand is loaded into a register first
                    isel_lower_seq_len(insn);
                    break;
                }

                case OP_MAKE_INTF: {
                    isel_lower_make_intf(insn);
                    break;
                }

                case OP_IS:
                case OP_AS: {
                    isel_lower_is_as(insn);
                    break;
                }

                case OP_STR: {
                    isel_lower_str(insn);
                    break;
                }

                case OP_SEQ_GET_SLICE: {
                    isel_lower_seq_get_slice(insn);
                    break;
                }
                case OP_SEQ_SET_SLICE: {
                    isel_lower_seq_set_slice(insn);
                    break;
                }

                case OP_CONTAINS:
                case OP_FMT: {
                    // a const operand is loaded into a register first
                    isel_lower_contains(insn);
                    break;
                }

                case OP_UNARY_NEG: {
                    isel_lower_unary_neg(insn);
                    break;
                }

                case OP_UNARY_NOT: {
                    isel_lower_unary_bit_not(insn);
                    break;
                }

                case OP_PRINT: {
                    isel_lower_print(insn);
                    break;
                }

                // other patterns...
                default: {
                    break;
                }
            }
        }
    }
}

void kl_do_isel(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    KlrFunc *fn;
    func_foreach(fn, m) {
        do_isel(fn);
        if (dump_lir_enabled()) {
            fprintf(stdout, "--- IR Dump After isel [@%s] ---\n", fn->name);
            klr_print_func(fn, stdout);
        }
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            do_isel(fn);
            if (dump_lir_enabled()) {
                fprintf(stdout, "--- IR Dump After isel [@%s::%s] ---\n", kls->name, fn->name);
                klr_print_func(fn, stdout);
            }
        }
    }
}

#ifdef __cplusplus
}
#endif
