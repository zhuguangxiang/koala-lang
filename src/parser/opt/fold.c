/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Constant folding with the semantics of the run time.
 *
 * The operands are values the analysis proved constant, not literals: the
 * program computes them on variables, so what a fold must reproduce is what
 * the interpreter and the native code do, not what the front-end accepts in
 * a literal (where an overflow is an error). An operation which the run time
 * leaves in a 64-bit register wraps in 64 bits, division by zero and a shift
 * count out of 0..63 fail, and a cast narrows with a check.
 *
 * A fold returns the constant replacing the operation, or NULL when the
 * operation must stay:
 *   - it may fail: division or modulo by zero, a shift count out of range,
 *     a float division or modulo by zero;
 *   - its result is not representable in the type of the instruction: the run
 *     time keeps such a value until a cast, which traps or wraps on it;
 *   - its operands are not numbers (nil is compared only to nil).
 */

#include "fold.h"
#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Is `v`, a 64-bit register value, in the range of the integer type `ts`? */
static int int_in_range(TypeSpec *ts, uint64_t v)
{
    if (ts->kind != TYPE_INT) return 0;

    int width = ts->int_flt_info.width;
    if (ts->int_flt_info.sign) {
        int64_t s = (int64_t)v;
        if (width == 1) return s >= INT8_MIN && s <= INT8_MAX;
        if (width == 2) return s >= INT16_MIN && s <= INT16_MAX;
        if (width == 4) return s >= INT32_MIN && s <= INT32_MAX;
        return 1;
    }

    if (width == 1) return v <= UINT8_MAX;
    if (width == 2) return v <= UINT16_MAX;
    if (width == 4) return v <= UINT32_MAX;
    return 1;
}

/*
 * The integer result `v` of an operation of type `ts`, signed or unsigned as
 * `ts` is, or NULL when `ts` is not an integer type of that sign or `v` does
 * not fit it.
 */
static KlrValue *int_result(TypeSpec *ts, int is_uint, uint64_t v, KlrModule *m)
{
    /* the type is signed or unsigned as the operands are */
    if (!ts || ts->kind != TYPE_INT || (ts->int_flt_info.sign != 0) == (is_uint != 0)) return NULL;
    if (!int_in_range(ts, v)) return NULL;
    return is_uint ? klr_const_uint(v, ts, m) : klr_const_int(v, ts, m);
}

static KlrValue *float_result(TypeSpec *ts, double v, KlrModule *m)
{
    if (!ts || !type_is_any_float(ts)) return NULL;
    return klr_const_float(v, ts, m);
}

KlrValue *klr_fold_binary(int code, TypeSpec *ts, KlrConst *a, KlrConst *b, KlrModule *m)
{
    if (code == OP_BINARY_EQ || code == OP_BINARY_NE) {
        /* nil is equal to nil only: a known non-nil constant never is */
        int a_nil = a->which == CONST_NONE;
        int b_nil = b->which == CONST_NONE;
        if (a_nil || b_nil) {
            int eq = a_nil && b_nil;
            return klr_const_bool(code == OP_BINARY_EQ ? eq : !eq, m);
        }
    }

    int is_uint;
    if (a->which == CONST_INT && b->which == CONST_INT) {
        is_uint = 0;
    } else if (a->which == CONST_UINT && b->which == CONST_UINT) {
        is_uint = 1;
    } else if (klr_const_is_float(a->which) && klr_const_is_float(b->which)) {
        double x = a->fval;
        double y = b->fval;
        switch (code) {
            case OP_BINARY_ADD:
                return float_result(ts, x + y, m);
            case OP_BINARY_SUB:
                return float_result(ts, x - y, m);
            case OP_BINARY_MUL:
                return float_result(ts, x * y, m);
            case OP_BINARY_DIV:
                if (y == 0.0) return NULL;
                return float_result(ts, x / y, m);
            case OP_BINARY_MOD:
                /* '%' is fmod, as the run time computes it */
                if (y == 0.0) return NULL;
                return float_result(ts, fmod(x, y), m);
            case OP_BINARY_EQ:
                return klr_const_bool(x == y, m);
            case OP_BINARY_NE:
                return klr_const_bool(x != y, m);
            case OP_BINARY_LT:
                return klr_const_bool(x < y, m);
            case OP_BINARY_LE:
                return klr_const_bool(x <= y, m);
            case OP_BINARY_GT:
                return klr_const_bool(x > y, m);
            case OP_BINARY_GE:
                return klr_const_bool(x >= y, m);
            default:
                return NULL;
        }
    } else {
        return NULL;
    }

    /*
     * unsigned arithmetic on the 64-bit registers: it never overflows in C,
     * and wraps as the run time does; the signed values are read back
     */
    uint64_t ua = a->ival;
    uint64_t ub = b->ival;
    int64_t sa = (int64_t)ua;
    int64_t sb = (int64_t)ub;
    int minus_one = !is_uint && sb == -1;
    uint64_t res;

    switch (code) {
        case OP_BINARY_ADD:
            res = ua + ub;
            break;
        case OP_BINARY_SUB:
            res = ua - ub;
            break;
        case OP_BINARY_MUL:
            res = ua * ub;
            break;
        case OP_BINARY_DIV:
            if (ub == 0) return NULL;
            /* INT64_MIN / -1 wraps to INT64_MIN at run time */
            res = minus_one ? 0 - ua : (is_uint ? ua / ub : (uint64_t)(sa / sb));
            break;
        case OP_BINARY_MOD:
            if (ub == 0) return NULL;
            /* INT64_MIN % -1 is 0 at run time */
            res = minus_one ? 0 : (is_uint ? ua % ub : (uint64_t)(sa % sb));
            break;
        case OP_BINARY_AND:
            res = ua & ub;
            break;
        case OP_BINARY_OR:
            res = ua | ub;
            break;
        case OP_BINARY_XOR:
            res = ua ^ ub;
            break;
        case OP_BINARY_SHL:
            /* the count is checked at run time: 0..63 */
            if (ub >= 64) return NULL;
            res = ua << ub;
            break;
        case OP_BINARY_SHR:
            if (ub >= 64) return NULL;
            res = is_uint ? ua >> ub : (uint64_t)(sa >> sb);
            break;
        case OP_BINARY_EQ:
            return klr_const_bool(ua == ub, m);
        case OP_BINARY_NE:
            return klr_const_bool(ua != ub, m);
        case OP_BINARY_LT:
            return klr_const_bool(is_uint ? ua < ub : sa < sb, m);
        case OP_BINARY_LE:
            return klr_const_bool(is_uint ? ua <= ub : sa <= sb, m);
        case OP_BINARY_GT:
            return klr_const_bool(is_uint ? ua > ub : sa > sb, m);
        case OP_BINARY_GE:
            return klr_const_bool(is_uint ? ua >= ub : sa >= sb, m);
        default:
            return NULL;
    }

    return int_result(ts, is_uint, res, m);
}

KlrValue *klr_fold_unary(int code, TypeSpec *ts, KlrConst *a, KlrModule *m)
{
    switch (code) {
        case OP_UNARY_NEG:
            /* INT64_MIN wraps, as '-' does at run time */
            if (a->which == CONST_INT) return int_result(ts, 0, 0 - a->ival, m);
            if (a->which == CONST_UINT) return int_result(ts, 1, 0 - a->ival, m);
            if (klr_const_is_float(a->which)) return float_result(ts, -a->fval, m);
            return NULL;
        case OP_UNARY_NOT:
            if (a->which == CONST_INT) return int_result(ts, 0, ~a->ival, m);
            if (a->which == CONST_UINT) return int_result(ts, 1, ~a->ival, m);
            return NULL;
        case OP_LNOT:
            if (a->which == CONST_BOOL) return klr_const_bool(!a->bval, m);
            return NULL;
        default:
            return NULL;
    }
}

/*
 * A cast between integer types, when the value is in the range of the
 * destination: a cast trapping on overflow accepts it, one wrapping keeps it.
 * The other casts are left to the run time.
 */
KlrValue *klr_fold_cast(TypeSpec *dst_ts, KlrConst *a, KlrModule *m)
{
    if (a->which == CONST_INT) return int_result(dst_ts, 0, a->ival, m);
    if (a->which == CONST_UINT) return int_result(dst_ts, 1, a->ival, m);
    return NULL;
}

/*
 * A constant tuple read at a constant in-range index: the element. The items
 * of a CONST_TUPLE are immutable constants (is_immutable_const in irgen), so
 * the element is returned as is, no new constant is built. A non-tuple object,
 * a non-int index, or a negative / out-of-range index returns NULL: the run
 * time keeps its indexing error and site. A nested tuple element is itself a
 * CONST_TUPLE and folds again on the next read.
 */
KlrValue *klr_fold_seq_get(KlrConst *obj, KlrConst *idx)
{
    if (obj->which != CONST_TUPLE || idx->which != CONST_INT) return NULL;

    int64_t i = (int64_t)idx->ival;
    if (i < 0 || i >= obj->len) return NULL;

    return vector_at(obj->list, (int)i);
}

/*
 * A constant range field read (start / end / step): the corresponding bound,
 * already a constant in the range, returned as is. Any other field returns NULL.
 */
KlrValue *klr_fold_range_field(KlrConst *range, const char *name)
{
    if (range->which != CONST_RANGE) return NULL;

    int idx;
    if (!strcmp(name, "start")) {
        idx = 0;
    } else if (!strcmp(name, "end")) {
        idx = 1;
    } else if (!strcmp(name, "step")) {
        idx = 2;
    } else {
        return NULL;
    }

    return vector_at(range->list, idx);
}

#ifdef __cplusplus
}
#endif
