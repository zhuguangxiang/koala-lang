/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Constant folding and compile-time diagnostics for the SSA SCCP pass.
 *
 * Folding reproduces the semantics of the run time: the operands are values
 * the analysis proved constant, computed on variables, so what a fold must
 * reproduce is what the interpreter and the native code do. An operation the
 * run time leaves in a 64-bit register wraps in 64 bits (unary '-', '~', the
 * bitwise ops and shifts), an integer division by zero or a shift count out of
 * 0..63 fails, and a cast narrows with a check. A float division by zero is
 * IEEE-defined (inf/nan) and folds, as -O1's const-copy-prop does.
 *
 * Diagnostics enforce the Go-style constant rules, as the traditional -O1
 * const-copy-prop pass does: a constant integer overflow in '+', '-', '*',
 * '/', '%' is an error (not a wrap), a constant cast overflow or precision loss
 * is an error, a constant integer zero divisor is an error even when the
 * dividend is a variable, and a shift count out of range is an error. An
 * operation that must fail or overflow is not folded (the fold returns NULL,
 * the lattice stays BOTTOM): the run time then keeps the failure for an inlined
 * instruction, whose operands may come from arguments and which the
 * diagnostics exempt.
 *
 * A fold returns the constant replacing the operation, or NULL when the
 * operation must stay: it may fail, its result is not representable in the
 * type of the instruction, or its operands are not foldable (nil is compared
 * only to nil).
 */

#include "sccp_fold.h"
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include "log.h"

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
    if (is_uint) return klr_const_uint(v, ts, m);
    return klr_const_int(v, ts, m);
}

static KlrValue *float_result(TypeSpec *ts, double v, KlrModule *m)
{
    if (!ts || !type_is_any_float(ts)) return NULL;
    return klr_const_float(v, ts, m);
}

/*
 * Floating type name for diagnostics: bfloat16 has its own kind but width 2
 * like float16, so it must be dispatched by kind, not derived from the width.
 */
static const char *flt_type_name(TypeSpec *ts)
{
    if (ts->kind == TYPE_BFLOAT16) return "bfloat16";
    if (ts->int_flt_info.width == 2) return "float16";
    if (ts->int_flt_info.width == 4) return "float32";
    return "float64";
}

/* ------ cast validity checks, shared by the fold and the diagnostics ------ */

/*
 * A cast is valid (CAST_OK) or fails with a kind the diagnostics turn into a
 * message. The checks follow the Go spec: a constant overflow or precision loss
 * is forbidden. They compute the destination value as well (fout for a float
 * destination, iout for an integer one), so a valid cast folds without redoing
 * the conversion.
 */
enum {
    CAST_OK = 0,
    CAST_INT_OVERFLOW,       /* integer overflow in cast */
    CAST_INT_NEG_OVERFLOW,   /* negative int cast to uint */
    CAST_FLOAT_OVERFLOW,     /* float overflow / precision loss in cast */
    CAST_FLOAT_NEG_OVERFLOW, /* negative float cast to uint */
};

#define FLOAT64_UPPER_BOUND_FOR_INT64  9223372036854775808.0
#define FLOAT64_LOWER_BOUND_FOR_INT64  -9223372036854775809.0
#define FLOAT64_UPPER_BOUND_FOR_UINT64 18446744073709551616.0
#define FLOAT32_UPPER_BOUND_FOR_UINT64 18446744073709551616.0f

static int check_int_cast(TypeSpec *dst_ts, KlrConst *c, double *fout)
{
    int src_width = c->len;
    int64_t val = (int64_t)c->ival;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        if (dst_sign) {
            /* signed -> signed: constant overflow is always an error */
            if (src_width > dst_width) {
                if (dst_width == 1 && (val < INT8_MIN || val > INT8_MAX)) return CAST_INT_OVERFLOW;
                if (dst_width == 2 && (val < INT16_MIN || val > INT16_MAX))
                    return CAST_INT_OVERFLOW;
                if (dst_width == 4 && (val < INT32_MIN || val > INT32_MAX))
                    return CAST_INT_OVERFLOW;
            }
        } else {
            /* signed -> unsigned: constant overflow is always an error */
            if (val < 0) return CAST_INT_NEG_OVERFLOW;
            if (src_width > dst_width) {
                if (dst_width == 1 && (uint64_t)val > UINT8_MAX) return CAST_INT_OVERFLOW;
                if (dst_width == 2 && (uint64_t)val > UINT16_MAX) return CAST_INT_OVERFLOW;
                if (dst_width == 4 && (uint64_t)val > UINT32_MAX) return CAST_INT_OVERFLOW;
            }
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        /* signed int -> float: constant precision loss is always forbidden */
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)val;
            if (isinf(h) || (int64_t)h != val) return CAST_FLOAT_OVERFLOW;
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)val;
            if (isinf(f) || (int64_t)f != val) return CAST_FLOAT_OVERFLOW;
            if (fout) *fout = (double)f;
        } else {
            double d = (double)val;
            if (isinf(d) || (int64_t)d != val) return CAST_FLOAT_OVERFLOW;
            if (fout) *fout = d;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        /* signed int -> bfloat16: constant precision loss is always forbidden */
        __bf16 b = (__bf16)val;
        if (isinf(b) || (int64_t)b != val) return CAST_FLOAT_OVERFLOW;
        if (fout) *fout = (double)b;
    }

    return CAST_OK;
}

static int check_uint_cast(TypeSpec *dst_ts, KlrConst *c, double *fout)
{
    int src_width = c->len;
    uint64_t val = c->ival;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        if (dst_sign) {
            /* uint -> signed */
            if (dst_width == 1 && val > INT8_MAX) return CAST_INT_OVERFLOW;
            if (dst_width == 2 && val > INT16_MAX) return CAST_INT_OVERFLOW;
            if (dst_width == 4 && val > INT32_MAX) return CAST_INT_OVERFLOW;
            if (dst_width == 8 && val > (uint64_t)INT64_MAX) return CAST_INT_OVERFLOW;
        } else {
            /* uint -> unsigned */
            if (src_width > dst_width) {
                if (dst_width == 1 && val > UINT8_MAX) return CAST_INT_OVERFLOW;
                if (dst_width == 2 && val > UINT16_MAX) return CAST_INT_OVERFLOW;
                if (dst_width == 4 && val > UINT32_MAX) return CAST_INT_OVERFLOW;
            }
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        /* uint -> float: constant precision loss is always forbidden */
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)val;
            if (isinf(h) || h >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)h != val) {
                return CAST_FLOAT_OVERFLOW;
            }
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)val;
            if (isinf(f) || f >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)f != val) {
                return CAST_FLOAT_OVERFLOW;
            }
            if (fout) *fout = (double)f;
        } else {
            double d = (double)val;
            if (isinf(d) || d >= FLOAT64_UPPER_BOUND_FOR_UINT64 || (uint64_t)d != val) {
                return CAST_FLOAT_OVERFLOW;
            }
            if (fout) *fout = d;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        /* uint -> bfloat16: constant precision loss is always forbidden */
        __bf16 b = (__bf16)val;
        if (isinf(b) || b >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)b != val) {
            return CAST_FLOAT_OVERFLOW;
        }
        if (fout) *fout = (double)b;
    }

    return CAST_OK;
}

static int check_float_cast(TypeSpec *dst_ts, KlrConst *c, double *fout, int64_t *iout)
{
    double v = c->fval;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        /* NaN conversion is always mathematically invalid for constants */
        if (isnan(v)) return CAST_INT_OVERFLOW;

        if (dst_sign) {
            /* float -> signed: truncation or bounds mismatch is an error */
            if (v >= FLOAT64_UPPER_BOUND_FOR_INT64 || v <= FLOAT64_LOWER_BOUND_FOR_INT64) {
                return CAST_INT_OVERFLOW;
            }

            int64_t ival = (int64_t)v;
            if ((double)ival != v) return CAST_INT_OVERFLOW; /* decimal truncated */
            if (dst_width == 1 && (ival < INT8_MIN || ival > INT8_MAX)) return CAST_INT_OVERFLOW;
            if (dst_width == 2 && (ival < INT16_MIN || ival > INT16_MAX)) return CAST_INT_OVERFLOW;
            if (dst_width == 4 && (ival < INT32_MIN || ival > INT32_MAX)) return CAST_INT_OVERFLOW;
            if (iout) *iout = ival;
        } else {
            /* float -> unsigned: truncation or bounds mismatch is an error */
            if (v < 0.0) return CAST_FLOAT_NEG_OVERFLOW;
            if (v >= FLOAT64_UPPER_BOUND_FOR_UINT64) return CAST_INT_OVERFLOW;

            uint64_t uval = (uint64_t)v;
            if ((double)uval != v) return CAST_INT_OVERFLOW; /* decimal truncated */
            if (dst_width == 1 && uval > UINT8_MAX) return CAST_INT_OVERFLOW;
            if (dst_width == 2 && uval > UINT16_MAX) return CAST_INT_OVERFLOW;
            if (dst_width == 4 && uval > UINT32_MAX) return CAST_INT_OVERFLOW;
            if (iout) *iout = (int64_t)uval;
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        /*
         * float -> float: narrowing precision loss is forbidden. Round to the
         * destination format and compare: f16 <-> bf16 share width 2 but differ
         * in layout, so the check must not rely on a width comparison.
         */
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)v;
            if (isinf(h) || (double)h != v) return CAST_FLOAT_OVERFLOW;
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)v;
            if (isinf(f) || (double)f != v) return CAST_FLOAT_OVERFLOW;
            if (fout) *fout = (double)f;
        } else {
            /* float64: f16/bf16/f32 all widen exactly */
            if (fout) *fout = v;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        /* float -> bfloat16: round to bf16 and compare */
        __bf16 b = (__bf16)v;
        if (isinf(b) || (double)b != v) return CAST_FLOAT_OVERFLOW;
        if (fout) *fout = (double)b;
    }

    return CAST_OK;
}

KlrValue *klr_fold_binary(int code, TypeSpec *ts, KlrConst *a, KlrConst *b, KlrModule *m)
{
    if (code == OP_BINARY_EQ || code == OP_BINARY_NE) {
        /* nil is equal to nil only: a known non-nil constant never is */
        int a_nil = a->which == CONST_NONE;
        int b_nil = b->which == CONST_NONE;
        if (a_nil || b_nil) {
            int eq = a_nil && b_nil;
            if (code == OP_BINARY_NE) eq = !eq;
            return klr_const_bool(eq, m);
        }

        /* string and bool constants compare by value */
        if (a->which == CONST_STR && b->which == CONST_STR) {
            int eq = a->len == b->len && !memcmp(a->sval, b->sval, a->len);
            if (code == OP_BINARY_NE) eq = !eq;
            return klr_const_bool(eq, m);
        }
        if (a->which == CONST_BOOL && b->which == CONST_BOOL) {
            int eq = a->bval == b->bval;
            if (code == OP_BINARY_NE) eq = !eq;
            return klr_const_bool(eq, m);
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
                // float div by zero is IEEE-defined (inf/nan): fold it as -O1's
                // const-copy-prop does; only an integer zero divisor is an error
                return float_result(ts, x / y, m);
            case OP_BINARY_MOD: {
                /*
                 * '%' folds as -O1's const-copy-prop and the front end do:
                 * fmod with a negative result shifted by the divisor. The run
                 * time (interpreter and JIT) keeps plain fmod; that split is
                 * tracked in gh-168. fmod(x, 0.0) is nan.
                 */
                double res = fmod(x, y);
                if (res < 0.0) res += y;
                return float_result(ts, res, m);
            }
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
     * Integer arithmetic on the 64-bit registers. '+', '-', '*', '/', '%' do
     * not fold when they overflow: a constant overflow is a compile-time error
     * (Go rules), the lattice stays BOTTOM and the diagnostics report it, or the
     * run time wraps it for an inlined instruction. The bitwise ops and shifts
     * wrap as the run time does.
     */
    uint64_t ua = a->ival;
    uint64_t ub = b->ival;
    int64_t sa = (int64_t)ua;
    int64_t sb = (int64_t)ub;
    uint64_t res;
    int overflow = 0;

    switch (code) {
        case OP_BINARY_ADD:
            if (is_uint) {
                overflow = __builtin_add_overflow(ua, ub, &res);
            } else {
                int64_t sres;
                overflow = __builtin_add_overflow(sa, sb, &sres);
                res = (uint64_t)sres;
            }
            break;
        case OP_BINARY_SUB:
            if (is_uint) {
                overflow = __builtin_sub_overflow(ua, ub, &res);
            } else {
                int64_t sres;
                overflow = __builtin_sub_overflow(sa, sb, &sres);
                res = (uint64_t)sres;
            }
            break;
        case OP_BINARY_MUL:
            if (is_uint) {
                overflow = __builtin_mul_overflow(ua, ub, &res);
            } else {
                int64_t sres;
                overflow = __builtin_mul_overflow(sa, sb, &sres);
                res = (uint64_t)sres;
            }
            break;
        case OP_BINARY_DIV:
            if (ub == 0) return NULL;
            /* INT64_MIN / -1 overflows: not folded, diagnosed or left to run time */
            if (!is_uint && sa == INT64_MIN && sb == -1) return NULL;
            if (is_uint) {
                res = ua / ub;
            } else {
                res = (uint64_t)(sa / sb);
            }
            break;
        case OP_BINARY_MOD:
            if (ub == 0) return NULL;
            /* INT64_MIN % -1 overflows: not folded, diagnosed or left to run time */
            if (!is_uint && sa == INT64_MIN && sb == -1) return NULL;
            if (is_uint) {
                res = ua % ub;
            } else {
                res = (uint64_t)(sa % sb);
            }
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
            if (is_uint) {
                res = ua >> ub;
            } else {
                res = (uint64_t)(sa >> sb);
            }
            break;
        case OP_BINARY_EQ:
            return klr_const_bool(ua == ub, m);
        case OP_BINARY_NE:
            return klr_const_bool(ua != ub, m);
        case OP_BINARY_LT:
            if (is_uint) return klr_const_bool(ua < ub, m);
            return klr_const_bool(sa < sb, m);
        case OP_BINARY_LE:
            if (is_uint) return klr_const_bool(ua <= ub, m);
            return klr_const_bool(sa <= sb, m);
        case OP_BINARY_GT:
            if (is_uint) return klr_const_bool(ua > ub, m);
            return klr_const_bool(sa > sb, m);
        case OP_BINARY_GE:
            if (is_uint) return klr_const_bool(ua >= ub, m);
            return klr_const_bool(sa >= sb, m);
        default:
            return NULL;
    }

    if (overflow) return NULL;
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
 * A constant cast valid in the destination type: integer <-> integer, integer
 * <-> float, float narrowing, boxing into any, and the unwrapping cast of a
 * non-nil constant of the same type. A cast that overflows or loses precision
 * is not folded (NULL): the diagnostics report it, or the run time traps/wraps
 * it for an inlined instruction. The nil unwrap is left to the run time
 * nil_check.
 */
KlrValue *klr_fold_cast(TypeSpec *dst_ts, KlrConst *a, KlrModule *m)
{
    double f = 0.0;
    int64_t iv = 0;

    if (a->which == CONST_INT) {
        if (check_int_cast(dst_ts, a, &f) != CAST_OK) return NULL;
        if (type_is_any_or_opt_any(dst_ts)) return (KlrValue *)a;
        if (dst_ts->kind == TYPE_FLOAT || dst_ts->kind == TYPE_BFLOAT16) {
            return klr_const_float(f, dst_ts, m);
        }
        if (dst_ts->int_flt_info.sign) return klr_const_int(a->ival, dst_ts, m);
        return klr_const_uint(a->ival, dst_ts, m);
    }

    if (a->which == CONST_UINT) {
        if (check_uint_cast(dst_ts, a, &f) != CAST_OK) return NULL;
        if (type_is_any_or_opt_any(dst_ts)) return (KlrValue *)a;
        if (dst_ts->kind == TYPE_FLOAT || dst_ts->kind == TYPE_BFLOAT16) {
            return klr_const_float(f, dst_ts, m);
        }
        if (dst_ts->int_flt_info.sign) return klr_const_int(a->ival, dst_ts, m);
        return klr_const_uint(a->ival, dst_ts, m);
    }

    if (klr_const_is_float(a->which)) {
        if (check_float_cast(dst_ts, a, &f, &iv) != CAST_OK) return NULL;
        if (type_is_any_or_opt_any(dst_ts)) return (KlrValue *)a;
        if (dst_ts->kind == TYPE_FLOAT || dst_ts->kind == TYPE_BFLOAT16) {
            return klr_const_float(f, dst_ts, m);
        }
        if (dst_ts->int_flt_info.sign) return klr_const_int(iv, dst_ts, m);
        return klr_const_uint(iv, dst_ts, m);
    }

    /* unwrapping cast of a non-nil constant of the same type, e.g. 'a' str? -> str */
    if (a->ts == dst_ts) return (KlrValue *)a;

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

/* ------ compile-time diagnostics ------ */

/* The cast error message for a failed check, by source kind and error code. */
static void report_cast_error(KlrInsn *insn, KlrConst *c, int code, KlrModule *m)
{
    TypeSpec *dst_ts = insn->ts;
    int src_width = c->len;
    KlrLocInfo *loc = &insn->loc;
    const char *sign_name = "uint";
    if (dst_ts->int_flt_info.sign) sign_name = "int";

    if (c->which == CONST_INT) {
        if (code == CAST_INT_NEG_OVERFLOW) {
            klr_error(loc,
                      "constant integer overflow in cast: cannot cast negative int%d to uint%d",
                      src_width * 8, dst_ts->int_flt_info.width * 8);
        } else if (code == CAST_INT_OVERFLOW) {
            klr_error(loc, "constant integer overflow in cast: cannot cast from int%d to %s%d",
                      src_width * 8, sign_name, dst_ts->int_flt_info.width * 8);
        } else {
            klr_error(loc, "constant float overflow in cast: cannot cast from int%d to %s",
                      src_width * 8, flt_type_name(dst_ts));
        }
        return;
    }

    if (c->which == CONST_UINT) {
        if (code == CAST_INT_OVERFLOW) {
            klr_error(loc, "constant integer overflow in cast: cannot cast from uint%d to %s%d",
                      src_width * 8, sign_name, dst_ts->int_flt_info.width * 8);
        } else {
            klr_error(loc, "constant float overflow in cast: cannot cast from uint%d to %s",
                      src_width * 8, flt_type_name(dst_ts));
        }
        return;
    }

    /* float source */
    if (code == CAST_FLOAT_NEG_OVERFLOW) {
        klr_error(loc, "constant float overflow in cast: cannot cast negative %s to uint%d",
                  flt_type_name(c->ts), dst_ts->int_flt_info.width * 8);
    } else if (code == CAST_INT_OVERFLOW) {
        klr_error(loc, "constant float overflow in cast: cannot cast from %s to %s%d",
                  flt_type_name(c->ts), sign_name, dst_ts->int_flt_info.width * 8);
    } else {
        klr_error(loc, "constant float overflow in cast: cannot cast from %s to %s",
                  flt_type_name(c->ts), flt_type_name(dst_ts));
    }
}

int klr_sccp_diagnose(KlrInsn *insn, KlrConst *lhs, KlrConst *rhs, KlrModule *m)
{
    OpCode op = insn->code;

    /* forced unwrap of nil: a warning, fires even for an inlined clone, but once */
    if (op == OP_IR_CAST && lhs && lhs->which == CONST_NONE && !type_is_optional(insn->ts)) {
        if (!(insn->flags & KLR_INSN_FLAGS_NIL_WARNED)) {
            klr_warn(&insn->loc, "forced unwrap ('!') of a nil value");
            insn->flags |= KLR_INSN_FLAGS_NIL_WARNED;
        }
        return 0;
    }

    if (insn->error) return 0;

    /* an inlined operand may come from an argument: leave the failure to run time */
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return 0;

    switch (op) {
        case OP_BINARY_DIV:
        case OP_BINARY_MOD: {
            /* a constant zero divisor is an error even when the dividend is a variable */
            if (rhs && (rhs->which == CONST_INT || rhs->which == CONST_UINT) && rhs->ival == 0) {
                klr_error(&insn->loc, "division by zero");
                insn->error = 1;
                return 1;
            }
            if (!lhs || !rhs) return 0;
            /* INT64_MIN / -1 (or %) overflows */
            if (lhs->which == CONST_INT && rhs->which == CONST_INT &&
                (int64_t)lhs->ival == INT64_MIN && (int64_t)rhs->ival == -1) {
                const char *name = "div";
                if (op == OP_BINARY_MOD) name = "mod";
                klr_error(&insn->loc, "signed integer overflow in binary %s", name);
                insn->error = 1;
                return 1;
            }
            return 0;
        }

        case OP_BINARY_ADD:
        case OP_BINARY_SUB:
        case OP_BINARY_MUL: {
            if (!lhs || !rhs) return 0;
            const char *name = "add";
            if (op == OP_BINARY_SUB) name = "sub";
            if (op == OP_BINARY_MUL) name = "mul";
            int overflow = 0;
            if (lhs->which == CONST_INT && rhs->which == CONST_INT) {
                int64_t res;
                int64_t a = (int64_t)lhs->ival;
                int64_t b = (int64_t)rhs->ival;
                if (op == OP_BINARY_ADD) overflow = __builtin_add_overflow(a, b, &res);
                if (op == OP_BINARY_SUB) overflow = __builtin_sub_overflow(a, b, &res);
                if (op == OP_BINARY_MUL) overflow = __builtin_mul_overflow(a, b, &res);
                if (overflow) {
                    klr_error(&insn->loc, "signed integer overflow in binary %s", name);
                    insn->error = 1;
                    return 1;
                }
            } else if (lhs->which == CONST_UINT && rhs->which == CONST_UINT) {
                uint64_t res;
                if (op == OP_BINARY_ADD)
                    overflow = __builtin_add_overflow(lhs->ival, rhs->ival, &res);
                if (op == OP_BINARY_SUB)
                    overflow = __builtin_sub_overflow(lhs->ival, rhs->ival, &res);
                if (op == OP_BINARY_MUL)
                    overflow = __builtin_mul_overflow(lhs->ival, rhs->ival, &res);
                if (overflow) {
                    klr_error(&insn->loc, "unsigned integer overflow in binary %s", name);
                    insn->error = 1;
                    return 1;
                }
            }
            return 0;
        }

        case OP_BINARY_SHL:
        case OP_BINARY_SHR: {
            if (!rhs) return 0;
            if (rhs->which != CONST_INT && rhs->which != CONST_UINT) return 0;
            if (insn_oper_ts(insn, 0)->kind != TYPE_INT) return 0;
            uint64_t count = rhs->ival;
            if (rhs->which == CONST_INT && (int64_t)count < 0) {
                klr_error(&insn->loc, "negative shift count: %" PRId64, (int64_t)count);
                insn->error = 1;
                return 1;
            }
            if (count >= 64) {
                klr_error(&insn->loc, "shift count out of range: %" PRIu64, count);
                insn->error = 1;
                return 1;
            }
            return 0;
        }

        case OP_IR_CAST: {
            if (!lhs) return 0;
            double f = 0.0;
            int64_t iv = 0;
            int code = CAST_OK;
            if (lhs->which == CONST_INT) {
                code = check_int_cast(insn->ts, lhs, &f);
            } else if (lhs->which == CONST_UINT) {
                code = check_uint_cast(insn->ts, lhs, &f);
            } else if (klr_const_is_float(lhs->which)) {
                code = check_float_cast(insn->ts, lhs, &f, &iv);
            } else {
                return 0;
            }
            if (code == CAST_OK) return 0;
            report_cast_error(insn, lhs, code, m);
            insn->error = 1;
            return 1;
        }

        default:
            return 0;
    }
}

#ifdef __cplusplus
}
#endif
