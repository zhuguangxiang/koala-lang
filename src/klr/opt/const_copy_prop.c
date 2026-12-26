/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <float.h>
#include <math.h>
#include "cmd.h"
#include "ir.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

int type_allowed_to_prop(TypeSpec *ts)
{
    // propagate scalars, str and deeply immutable aggregates (tuple/range, see
    // is_immutable_const in irgen); list/dict/class are mutable, never propagated
    if (ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16 ||
        ts->kind == TYPE_BOOL || ts->kind == TYPE_STR || type_is_range(ts) || type_is_tuple(ts)) {
        return 1;
    }

    if (type_is_optional(ts)) {
        TypeSpec *src = ts->opt.src;
        if (!src) return 1; // None is allowed to propagate
        return type_allowed_to_prop(src);
    }

    return 0;
}

// Floating point representation constants
#define FLOAT64_UPPER_BOUND_FOR_INT64  9223372036854775808.0
#define FLOAT64_LOWER_BOUND_FOR_INT64  -9223372036854775809.0
#define FLOAT64_UPPER_BOUND_FOR_UINT64 18446744073709551616.0
#define FLOAT32_UPPER_BOUND_FOR_UINT64 18446744073709551616.0f

/* Floating type name for diagnostics: bfloat16 has its own kind but width 2 like float16,
 * so it must be dispatched by kind, not derived from the width. */
static const char *flt_type_name(TypeSpec *ts)
{
    if (ts->kind == TYPE_BFLOAT16) return "bfloat16";
    if (ts->int_flt_info.width == 2) return "float16";
    if (ts->int_flt_info.width == 4) return "float32";
    return "float64";
}

static int check_int_const_cast_valid(KlrInsn *insn, KlrConst *c, KlrModule *m, double *fout)
{
    // an inlined cast may take an argument, a variable for the language: an overflow is left to
    // the runtime (trap or wrap), see the labels below
    TypeSpec *dst_ts = insn->ts;
    int src_width = c->len;
    int64_t val = (int64_t)c->ival;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        if (dst_sign) {
            // signed -> signed: following Go spec, constant overflow is always an error
            if (src_width > dst_width) {
                if (dst_width == 1 && (val < INT8_MIN || val > INT8_MAX)) goto int_overflow;
                if (dst_width == 2 && (val < INT16_MIN || val > INT16_MAX)) goto int_overflow;
                if (dst_width == 4 && (val < INT32_MIN || val > INT32_MAX)) goto int_overflow;
            }
        } else {
            // signed -> unsigned: following Go spec, constant overflow is always an error
            if (val < 0) goto int_neg_overflow;
            if (src_width > dst_width) {
                if (dst_width == 1 && (uint64_t)val > UINT8_MAX) goto int_overflow;
                if (dst_width == 2 && (uint64_t)val > UINT16_MAX) goto int_overflow;
                if (dst_width == 4 && (uint64_t)val > UINT32_MAX) goto int_overflow;
            }
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        // signed int -> float: constant precision loss is always forbidden
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)val;
            if (isinf(h) || (int64_t)h != val) goto float_overflow;
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)val;
            if (isinf(f) || (int64_t)f != val) goto float_overflow;
            if (fout) *fout = (double)f;
        } else {
            double d = (double)val;
            if (isinf(d) || (int64_t)d != val) goto float_overflow;
            if (fout) *fout = d;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        // signed int -> bfloat16: constant precision loss is always forbidden
        __bf16 b = (__bf16)val;
        if (isinf(b) || (int64_t)b != val) goto float_overflow;
        if (fout) *fout = (double)b;
    }
    return 0;

int_neg_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant integer overflow in cast: cannot cast negative int%d to uint%d",
              src_width * 8, dst_ts->int_flt_info.width * 8);
    insn->error = 1;
    return -1;

int_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant integer overflow in cast: cannot cast from int%d to %s%d",
              src_width * 8, dst_ts->int_flt_info.sign ? "int" : "uint",
              dst_ts->int_flt_info.width * 8);
    insn->error = 1;
    return -1;

float_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant float overflow in cast: cannot cast from int%d to %s",
              src_width * 8, flt_type_name(dst_ts));
    insn->error = 1;
    return -1;
}

static int check_uint_const_cast_valid(KlrInsn *insn, KlrConst *c, KlrModule *m, double *fout)
{
    TypeSpec *dst_ts = insn->ts;
    int src_width = c->len;
    uint64_t val = c->ival;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        // Following Go spec, constant overflow is always an error
        if (dst_sign) {
            // uint -> signed
            if (dst_width == 1 && val > INT8_MAX) goto int_overflow;
            if (dst_width == 2 && val > INT16_MAX) goto int_overflow;
            if (dst_width == 4 && val > INT32_MAX) goto int_overflow;
            if (dst_width == 8 && val > (uint64_t)INT64_MAX) goto int_overflow;
        } else {
            // uint -> unsigned
            if (src_width > dst_width) {
                if (dst_width == 1 && val > UINT8_MAX) goto int_overflow;
                if (dst_width == 2 && val > UINT16_MAX) goto int_overflow;
                if (dst_width == 4 && val > UINT32_MAX) goto int_overflow;
            }
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        // uint -> float: constant precision loss is always forbidden
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)val;
            if (isinf(h) || h >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)h != val) {
                goto float_overflow;
            }
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)val;
            if (isinf(f) || f >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)f != val) {
                goto float_overflow;
            }
            if (fout) *fout = (double)f;
        } else {
            double d = (double)val;
            if (isinf(d) || d >= FLOAT64_UPPER_BOUND_FOR_UINT64 || (uint64_t)d != val) {
                goto float_overflow;
            }
            if (fout) *fout = d;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        // uint -> bfloat16: constant precision loss is always forbidden
        __bf16 b = (__bf16)val;
        if (isinf(b) || b >= FLOAT32_UPPER_BOUND_FOR_UINT64 || (uint64_t)b != val) {
            goto float_overflow;
        }
        if (fout) *fout = (double)b;
    }
    return 0;

int_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant integer overflow in cast: cannot cast from uint%d to %s%d",
              src_width * 8, dst_ts->int_flt_info.sign ? "int" : "uint",
              dst_ts->int_flt_info.width * 8);
    insn->error = 1;
    return -1;

float_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant float overflow in cast: cannot cast from uint%d to %s",
              src_width * 8, flt_type_name(dst_ts));
    insn->error = 1;
    return -1;
}

static int check_float_const_cast_valid(KlrInsn *insn, KlrConst *c, KlrModule *m, double *fout,
                                        int64_t *iout)
{
    TypeSpec *dst_ts = insn->ts;
    int src_width = c->len;
    double v = c->fval;

    if (dst_ts->kind == TYPE_INT) {
        int dst_width = dst_ts->int_flt_info.width;
        int dst_sign = dst_ts->int_flt_info.sign;

        // NaN conversion is always mathematically invalid for constants, trigger error
        if (isnan(v)) goto int_overflow;

        if (dst_sign) {
            // float -> signed: constant truncation or bounds mismatch is an unconditional error
            if (v >= FLOAT64_UPPER_BOUND_FOR_INT64 || v <= FLOAT64_LOWER_BOUND_FOR_INT64) {
                goto int_overflow;
            }

            int64_t ival = (int64_t)v;
            if ((double)ival != v) goto int_overflow; // decimal truncated
            if (dst_width == 1 && (ival < INT8_MIN || ival > INT8_MAX)) goto int_overflow;
            if (dst_width == 2 && (ival < INT16_MIN || ival > INT16_MAX)) goto int_overflow;
            if (dst_width == 4 && (ival < INT32_MIN || ival > INT32_MAX)) goto int_overflow;
            if (iout) *iout = ival;
        } else {
            // float -> unsigned: constant truncation or bounds mismatch is an unconditional error
            if (v < 0.0) goto float_neg_overflow;
            if (v >= FLOAT64_UPPER_BOUND_FOR_UINT64) goto int_overflow;

            uint64_t uval = (uint64_t)v;
            if ((double)uval != v) goto int_overflow; // decimal truncated
            if (dst_width == 1 && uval > UINT8_MAX) goto int_overflow;
            if (dst_width == 2 && uval > UINT16_MAX) goto int_overflow;
            if (dst_width == 4 && uval > UINT32_MAX) goto int_overflow;
            if (iout) *iout = (int64_t)uval;
        }
    } else if (dst_ts->kind == TYPE_FLOAT) {
        // float -> float: constant narrowing precision loss is always forbidden.
        // Round to the destination format and compare: f16 <-> bf16 share width 2 but
        // differ in layout, so the check must not rely on a width comparison.
        int dst_width = dst_ts->int_flt_info.width;

        if (dst_width == 2) {
            _Float16 h = (_Float16)v;
            if (isinf(h) || (double)h != v) goto float_overflow;
            if (fout) *fout = (double)h;
        } else if (dst_width == 4) {
            float f = (float)v;
            if (isinf(f) || (double)f != v) goto float_overflow;
            if (fout) *fout = (double)f;
        } else {
            // float64: f16/bf16/f32 all widen exactly
            if (fout) *fout = v;
        }
    } else if (dst_ts->kind == TYPE_BFLOAT16) {
        // float -> bfloat16: round to bf16 and compare (covers f64/f32/f16/bf16 sources)
        __bf16 b = (__bf16)v;
        if (isinf(b) || (double)b != v) goto float_overflow;
        if (fout) *fout = (double)b;
    }
    return 0;

float_neg_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant float overflow in cast: cannot cast negative %s to uint%d",
              flt_type_name(c->ts), dst_ts->int_flt_info.width * 8);
    insn->error = 1;
    return -1;

int_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant float overflow in cast: cannot cast from %s to %s%d",
              flt_type_name(c->ts), dst_ts->int_flt_info.sign ? "int" : "uint",
              dst_ts->int_flt_info.width * 8);
    insn->error = 1;
    return -1;

float_overflow:
    if (insn->flags & KLR_INSN_FLAGS_INLINED) return -1;
    klr_error(&insn->loc, "constant float overflow in cast: cannot cast from %s to %s",
              flt_type_name(c->ts), flt_type_name(dst_ts));
    insn->error = 1;
    return -1;
}

#define int64_add_overflow __builtin_add_overflow
#define int64_sub_overflow __builtin_sub_overflow
#define int64_mul_overflow __builtin_mul_overflow

#define uint64_add_overflow __builtin_add_overflow
#define uint64_sub_overflow __builtin_sub_overflow
#define uint64_mul_overflow __builtin_mul_overflow

static int int64_div_overflow(int64_t a, int64_t b, int64_t *out)
{
    if (b == 0) return -1; // division by zero

    if (a == INT64_MIN && b == -1) return -1; // only overflow case

    *out = a / b;
    return 0;
}

static int uint64_div_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b == 0) return -1;

    *out = a / b;
    return 0;
}

static int int64_mod_overflow(int64_t a, int64_t b, int64_t *out)
{
    if (b == 0) return -1; // division by zero

    if (a == INT64_MIN && b == -1) return -1; // only overflow case

    *out = a % b;
    return 0;
}

static int uint64_mod_overflow(uint64_t a, uint64_t b, uint64_t *out)
{
    if (b == 0) return -1;

    *out = a % b;
    return 0;
}

/* An integer divisor is a constant zero: an error, even if the dividend is a variable(as Go). An
   inlined divisor may come from an argument, a variable, so the runtime raises it. Returns 1 if
   the divisor is a constant zero, which is never folded. */
static int check_int_div_by_zero(KlrInsn *insn, KlrModule *m)
{
    KlrValue *rhs = insn_oper_value(insn, 1);
    if (!klr_is_const(rhs)) return 0;

    KlrConst *rval = (KlrConst *)rhs;
    if (rval->which != CONST_INT && rval->which != CONST_UINT) return 0;
    if (rval->ival != 0) return 0;

    if (!(insn->flags & KLR_INSN_FLAGS_INLINED) && !insn->error) {
        klr_error(&insn->loc, "division by zero");
        insn->error = 1;
    }
    return 1;
}

// clang-format off

#define DEFINE_FOLD_BINARY_FUNC(opname, op) \
    static void __fold_binary_##opname##_insn(KlrInsn *insn, KlrModule *m) \
    { \
        KlrValue *lhs = insn_oper_value(insn, 0); \
        KlrValue *rhs = insn_oper_value(insn, 1); \
        if (klr_is_const(lhs) && klr_is_const(rhs)) { \
            KlrConst *lval = (KlrConst *)lhs; \
            KlrConst *rval = (KlrConst *)rhs; \
            if (lval->which == CONST_INT && rval->which == CONST_INT) { \
                log_info("fold binary" #opname "insn to const int:"); \
                log_insn(insn); \
                int64_t res; \
                int r = int64_##opname##_overflow((int64_t)lval->ival, \
                                                   (int64_t)rval->ival, &res); \
                if (r) { \
                    if (insn->flags & KLR_INSN_FLAGS_INLINED) return; \
                    KlrLocInfo *loc = &insn->loc; \
                    klr_error(loc, "signed integer overflow in binary " #opname); \
                    insn->error = 1; \
                    return; \
                } \
                KlrValue *const_res = klr_const_int(res, lval->ts, m); \
                replace_all_uses_with(const_res, (KlrValue *)insn); \
            } else if (lval->which == CONST_UINT && rval->which == CONST_UINT) { \
                log_info("fold binary" #opname "insn to const uint:"); \
                log_insn(insn); \
                uint64_t res; \
                int r = uint64_##opname##_overflow(lval->ival, rval->ival, &res); \
                if (r) { \
                    if (insn->flags & KLR_INSN_FLAGS_INLINED) return; \
                    KlrLocInfo *loc = &insn->loc; \
                    klr_error(loc, "unsigned integer overflow in binary " #opname); \
                    insn->error = 1; \
                    return; \
                } \
                KlrValue *const_res = klr_const_uint(res, lval->ts, m); \
                replace_all_uses_with(const_res, (KlrValue *)insn); \
            } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) { \
                log_info("fold binary" #opname "insn to const float:"); \
                log_insn(insn); \
                double res = lval->fval op rval->fval; \
                /* the result type is the instruction's, not the operand's: narrow floats \
                 * (f16/bf16) compute in float64, so lval->ts would keep the narrow tag */ \
                KlrValue *const_res = klr_const_float(res, insn->ts, m); \
                replace_all_uses_with(const_res, (KlrValue *)insn); \
            } \
        } \
    }

#define DEFINE_FOLD_BINARY_FUNC_NO_OVERFLOW(opname, op) \
    static void __fold_binary_##opname##_insn(KlrInsn *insn, KlrModule *m) \
    { \
        KlrValue *lhs = insn_oper_value(insn, 0); \
        KlrValue *rhs = insn_oper_value(insn, 1); \
        if (klr_is_const(lhs) && klr_is_const(rhs)) { \
            KlrConst *lval = (KlrConst *)lhs; \
            KlrConst *rval = (KlrConst *)rhs; \
            if (lval->which == CONST_INT && rval->which == CONST_INT) { \
                log_info("fold binary" #opname "insn to const int:"); \
                log_insn(insn); \
                int64_t res = (int64_t)lval->ival op (int64_t)rval->ival; \
                KlrValue *const_res = klr_const_int(res, lval->ts, m); \
                replace_all_uses_with(const_res, (KlrValue *)insn); \
            } else if (lval->which == CONST_UINT && rval->which == CONST_UINT) { \
                log_info("fold binary" #opname "insn to const uint:"); \
                log_insn(insn); \
                uint64_t res = lval->ival op rval->ival; \
                KlrValue *const_res = klr_const_uint(res, lval->ts, m); \
                replace_all_uses_with(const_res, (KlrValue *)insn); \
            } \
        } \
    }

// clang-format on

DEFINE_FOLD_BINARY_FUNC(add, +)
DEFINE_FOLD_BINARY_FUNC(sub, -)
DEFINE_FOLD_BINARY_FUNC(mul, *)
DEFINE_FOLD_BINARY_FUNC(div, /)

static void __fold_binary_mod_insn(KlrInsn *insn, KlrModule *m)
{
    KlrValue *lhs = insn_oper_value(insn, 0);
    KlrValue *rhs = insn_oper_value(insn, 1);
    if (klr_is_const(lhs) && klr_is_const(rhs)) {
        KlrConst *lval = (KlrConst *)lhs;
        KlrConst *rval = (KlrConst *)rhs;
        if (lval->which == CONST_INT && rval->which == CONST_INT) {
            log_info("fold binary mod insn to const int:");
            log_insn(insn);
            int64_t res;
            int r = int64_mod_overflow((int64_t)lval->ival, (int64_t)rval->ival, &res);
            if (r) {
                // an inlined operand may come from an argument: leave the overflow to the runtime
                if (insn->flags & KLR_INSN_FLAGS_INLINED) return;
                KlrLocInfo *loc = &insn->loc;
                klr_error(loc, "signed integer overflow in binary mod");
                insn->error = 1;
                return;
            }
            KlrValue *const_res = klr_const_int(res, lval->ts, m);
            replace_all_uses_with(const_res, (KlrValue *)insn);
        } else if (lval->which == CONST_UINT && rval->which == CONST_UINT) {
            log_info("fold binary mod insn to const uint:");
            log_insn(insn);
            uint64_t res;
            int r = uint64_mod_overflow(lval->ival, rval->ival, &res);
            if (r) {
                // an inlined operand may come from an argument: leave the overflow to the runtime
                if (insn->flags & KLR_INSN_FLAGS_INLINED) return;
                KlrLocInfo *loc = &insn->loc;
                klr_error(loc, "unsigned integer overflow in binary mod");
                insn->error = 1;
                return;
            }
            KlrValue *const_res = klr_const_uint(res, lval->ts, m);
            replace_all_uses_with(const_res, (KlrValue *)insn);
        } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
            log_info("fold binary mod insn to const float:");
            log_insn(insn);
            double res = fmod(lval->fval, rval->fval);
            if (res < 0) res += rval->fval;
            // narrow floats (f16/bf16) compute in float64: use the instruction's type
            KlrValue *const_res = klr_const_float(res, insn->ts, m);
            replace_all_uses_with(const_res, (KlrValue *)insn);
        }
    }
}

DEFINE_FOLD_BINARY_FUNC_NO_OVERFLOW(and, &)
DEFINE_FOLD_BINARY_FUNC_NO_OVERFLOW(or, |)
DEFINE_FOLD_BINARY_FUNC_NO_OVERFLOW(xor, ^)

/*
 * A count that became constant after propagation is checked here, whatever the left side is; the
 * parser already reported a literal or `const` count. A shift with both sides constant then goes
 * away, so the backend only sees a valid constant count.
 */
static void __fold_binary_shift_insn(KlrInsn *insn, KlrModule *m)
{
    if (insn->error) return;

    KlrValue *lhs = insn_oper_value(insn, 0);
    KlrValue *rhs = insn_oper_value(insn, 1);

    if (insn_oper_ts(insn, 0)->kind != TYPE_INT || !klr_is_const(rhs)) return;

    KlrConst *rval = (KlrConst *)rhs;
    if (rval->which != CONST_INT && rval->which != CONST_UINT) return;

    uint64_t count = (uint64_t)rval->ival;
    int invalid = (rval->which == CONST_INT && (int64_t)count < 0) || count >= 64;
    // the count of an inlined shift may come from an argument: leave it to the runtime check
    if (invalid && (insn->flags & KLR_INSN_FLAGS_INLINED)) return;

    if (rval->which == CONST_INT && (int64_t)count < 0) {
        klr_error(&insn->loc, "negative shift count: %" PRId64, (int64_t)count);
        insn->error = 1;
        return;
    }

    if (count >= 64) {
        klr_error(&insn->loc, "shift count out of range: %" PRIu64, count);
        insn->error = 1;
        return;
    }

    if (!klr_is_const(lhs)) return;

    KlrConst *lval = (KlrConst *)lhs;

    // the result takes the promoted 64-bit type of the insn, not the type of the left constant
    TypeSpec *ts = ((KlrValue *)insn)->ts;

    KlrValue *const_res = NULL;
    if (insn->code == OP_BINARY_SHL) {
        uint64_t bits = (uint64_t)lval->ival << count;
        if (lval->which == CONST_INT) const_res = klr_const_int((int64_t)bits, ts, m);
        if (lval->which == CONST_UINT) const_res = klr_const_uint(bits, ts, m);
    } else {
        if (lval->which == CONST_INT) {
            const_res = klr_const_int((int64_t)lval->ival >> count, ts, m);
        }
        if (lval->which == CONST_UINT) {
            const_res = klr_const_uint((uint64_t)lval->ival >> count, ts, m);
        }
    }

    if (const_res) {
        log_info("fold binary shift insn to const:");
        log_insn(insn);
        replace_all_uses_with(const_res, (KlrValue *)insn);
    }
}

// 'x!' with 'x' being nil, e.g. 'cast %x str? to str': keep 'x' so isel lowers it to
// nil_check, which panics at runtime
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

// replace_all_uses_with, but a nil is not propagated into the unwrapping cast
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
 * `neg` and `not` (bitwise) of a constant. irgen casts the operand to the result type
 * (int64, uint64 or float64, see emit_ir_unary()), so the constant is computed in that type
 * and wraps like the VM: -INT64_MIN is INT64_MIN, -1 of uint64 is UINT64_MAX.
 */
static void fold_unary_int(KlrInsn *insn, KlrModule *m)
{
    KlrValue *val = insn_oper_value(insn, 0);
    if (!klr_is_const(val)) return;

    KlrConst *c = (KlrConst *)val;
    TypeSpec *ts = insn->ts;
    int neg = insn->code == OP_UNARY_NEG;
    KlrValue *res = NULL;

    if (klr_const_is_float(c->which)) {
        ASSERT(neg);
        res = klr_const_float(-c->fval, ts, m);
    } else if (c->which == CONST_INT || c->which == CONST_UINT) {
        uint64_t v = neg ? (uint64_t)0 - c->ival : ~c->ival;
        int bits = ts->kind == TYPE_INT ? ts->int_flt_info.width * 8 : 64;
        if (bits < 64) {
            /* not promoted (should not happen): keep the value in range of its type */
            uint64_t mask = (1ULL << bits) - 1;
            v &= mask;
            if (c->which == CONST_INT && (v >> (bits - 1)) & 1) v |= ~mask;
        }
        res = (c->which == CONST_INT) ? klr_const_int(v, ts, m) : klr_const_uint(v, ts, m);
    } else {
        return;
    }

    log_info("fold unary %s insn to const:", neg ? "neg" : "not");
    log_insn(insn);
    replace_all_uses_with(res, (KlrValue *)insn);
}

/*
 * The comparison with the inverted result, or 0 when it has none: `!(a < b)` is not `a >= b`
 * for floats, both are false when a or b is NaN; `==` and `!=` are inverses for any type.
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
            return is_float ? 0 : OP_BINARY_GE;
        case OP_BINARY_LE:
            return is_float ? 0 : OP_BINARY_GT;
        case OP_BINARY_GT:
            return is_float ? 0 : OP_BINARY_LE;
        case OP_BINARY_GE:
            return is_float ? 0 : OP_BINARY_LT;
        default:
            return 0;
    }
}

/*
 * Logical not:
 *   lnot true          -> false
 *   lnot (lnot %x)     -> %x
 *   lnot (lt %a, %b)   -> ge %a, %b     (the comparison has no other use; not for floats)
 */
static void fold_lnot(KlrInsn *insn, KlrModule *m)
{
    KlrValue *val = insn_oper_value(insn, 0);
    ASSERT(insn_oper_ts(insn, 0) == bool_type_spec());

    if (klr_is_const(val)) {
        KlrConst *c = (KlrConst *)val;
        ASSERT(c->which == CONST_BOOL);
        KlrValue *res = klr_const_bool(!c->bval, m);
        replace_all_uses_with(res, (KlrValue *)insn);
        return;
    }

    /* a dead `lnot` must not flip its comparison (again and again) */
    if (insn->use_count == 0 || !klr_is_insn(val)) return;

    KlrInsn *def = (KlrInsn *)val;
    if (def->code == OP_LNOT) {
        log_info("fold double lnot:");
        log_insn(insn);
        replace_all_uses_with(insn_oper_value(def, 0), (KlrValue *)insn);
        return;
    }

    OpCode inv = invert_cmp(def);
    if (inv && def->use_count == 1) {
        log_info("fold lnot of a comparison:");
        log_insn(insn);
        def->code = inv;
        replace_all_uses_with(val, (KlrValue *)insn);
    }
}

/* A class literal used as a value (KLR_VALUE_KLASS / EXT_KLASS): an immutable
 * type-object singleton. irgen resolves every reference of a class to the same
 * symbol pointer (sym->ir_val), so two such operands denote the same class iff
 * they are pointer-equal.
 */
static int is_class_symbol(KlrValue *val)
{
    return val->kind == KLR_VALUE_KLASS || val->kind == KLR_VALUE_EXT_KLASS;
}

static int do_fold(KlrInsn *insn, KlrFunc *fn)
{
    KlrModule *m = fn->module;
    OpCode op = insn->code;

    if (op == OP_GLOBAL_SET || op == OP_GLOBAL_GET) {
        return 0;
    }

    if (op == OP_IR_CALL && (insn->flags & KLR_INSN_FLAGS_CONST)) {
        return 0;
    }

    int changed = 0;

    KlrUse *use;
    insn_oper_use_foreach(use, insn) {
        if (use->is_def) continue;
        KlrValue *val = use->ref;
        if (val && klr_is_local(val)) {
            KlrInsn *src = (KlrInsn *)val;
            // from current basic block local variable map, get the latest
            // value(const/insn) for this local variable
            KlrValue *_val = klr_get_local_var(insn->bb, src);
            if (_val) {
                if (is_nil_unwrap(insn, _val)) {
                    log_info("forced unwrap of nil:");
                    log_insn(insn);
                } else if (klr_is_const(_val)) {
                    // Constant Propagation: Always replace local variables with
                    // known constants to enable further folding.
                    log_info("operand %d-th of insn(/) is const value:", i__);
                    log_insn(insn);
                    set_operand_at(insn, i__, _val);
                    changed = 1;
                } else {
                    if (insn->code == OP_RET) {
                        // Special Case for Return: Enable operand forwarding even for
                        // non-constants. This bypasses the local variable, making its
                        // last 'move' instruction redundant and eligible for DCE.
                        log_info("ret operand optimized: forwarding non-const value");
                        set_operand_at(insn, i__, _val);
                        changed = 1;
                    } else {
                        // Non-Constant Propagation: We generally disallow this to
                        // avoid extending variable lifetimes, which would complicate
                        // register allocation in our non-pure SSA IR. (Ref:
                        // bench/loop-sum.kl)
                        log_info(
                            "operand %d-th of insn(/) cannot be replaced with non-const "
                            "value/insn:",
                            i__);
                        log_insn(insn);
                        klr_clear_local_var(insn->bb, src);
                    }
                }
            }
        }
    }

    switch (op) {
        case OP_BINARY_ADD: {
            __fold_binary_add_insn(insn, m);
            break;
        }

        case OP_BINARY_SUB: {
            __fold_binary_sub_insn(insn, m);
            break;
        }

        case OP_BINARY_MUL: {
            __fold_binary_mul_insn(insn, m);
            break;
        }

        case OP_BINARY_DIV: {
            if (check_int_div_by_zero(insn, m)) break;
            __fold_binary_div_insn(insn, m);
            break;
        }

        case OP_BINARY_MOD: {
            if (check_int_div_by_zero(insn, m)) break;
            __fold_binary_mod_insn(insn, m);
            break;
        }

        case OP_BINARY_AND: {
            __fold_binary_and_insn(insn, m);
            break;
        }
        case OP_BINARY_OR: {
            __fold_binary_or_insn(insn, m);
            break;
        }
        case OP_BINARY_XOR: {
            __fold_binary_xor_insn(insn, m);
            break;
        }

        case OP_BINARY_SHL:
        case OP_BINARY_SHR: {
            __fold_binary_shift_insn(insn, m);
            break;
        }

        case OP_BINARY_GT: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT)) {
                    log_info("fold binary cmp_gt(int) insn to const bool:");
                    log_insn(insn);
                    int res = (int64_t)lval->ival > (int64_t)rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_gt(uint) insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival > rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_gt(flt) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval > rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_BINARY_GE: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT)) {
                    log_info("fold binary cmp_ge(int) insn to const bool:");
                    log_insn(insn);
                    int res = (int64_t)lval->ival >= (int64_t)rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_ge(uint) insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival >= rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_ge(flt) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval >= rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_BINARY_LT: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT)) {
                    log_info("fold binary cmp_lt(int) insn to const bool:");
                    log_insn(insn);
                    int res = (int64_t)lval->ival < (int64_t)rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_lt(uint) insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival < rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_lt(flt) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval < rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_BINARY_LE: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT)) {
                    log_info("fold binary cmp_le(int) insn to const bool:");
                    log_insn(insn);
                    int res = (int64_t)lval->ival <= (int64_t)rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_le(uint) insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival <= rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_le(flt) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval <= rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_BINARY_EQ: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            /* `T == T` is true, distinct classes `T1 == T2` is false */
            if (is_class_symbol(lhs) && is_class_symbol(rhs)) {
                log_info("fold binary cmp_eq(type) insn to const bool:");
                log_insn(insn);
                int res = lhs == rhs;
                KlrValue *const_res = klr_const_bool(res, fn->module);
                replace_all_uses_with(const_res, (KlrValue *)insn);
                break;
            }
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT) ||
                    (lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_eq insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival == rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_eq(float) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval == rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_BOOL && rval->which == CONST_BOOL) {
                    log_info("fold binary cmp_eq(bool) insn to const bool:");
                    log_insn(insn);
                    int res = lval->bval == rval->bval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_STR && rval->which == CONST_STR) {
                    log_info("fold binary cmp_eq(str) insn to const bool:");
                    log_insn(insn);
                    int res = lval->len == rval->len && !memcmp(lval->sval, rval->sval, lval->len);
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_NONE && rval->which == CONST_NONE) {
                    log_info("fold binary cmp_eq(nil) insn to const bool:");
                    log_insn(insn);
                    KlrValue *const_res = klr_const_bool(1, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_NONE) != (rval->which == CONST_NONE)) {
                    // nil is only equal to nil: a known non-nil constant never is
                    log_info("fold binary cmp_eq(nil-mixed) insn to const bool:");
                    log_insn(insn);
                    KlrValue *const_res = klr_const_bool(0, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_BINARY_NE: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);
            /* `T != T` is false, distinct classes `T1 != T2` is true */
            if (is_class_symbol(lhs) && is_class_symbol(rhs)) {
                log_info("fold binary cmp_ne(type) insn to const bool:");
                log_insn(insn);
                int res = lhs != rhs;
                KlrValue *const_res = klr_const_bool(res, fn->module);
                replace_all_uses_with(const_res, (KlrValue *)insn);
                break;
            }
            if (klr_is_const(lhs) && klr_is_const(rhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                KlrConst *rval = (KlrConst *)rhs;
                if ((lval->which == CONST_INT && rval->which == CONST_INT) ||
                    (lval->which == CONST_UINT && rval->which == CONST_UINT)) {
                    log_info("fold binary cmp_ne insn to const bool:");
                    log_insn(insn);
                    int res = lval->ival != rval->ival;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (klr_const_is_float(lval->which) && klr_const_is_float(rval->which)) {
                    log_info("fold binary cmp_ne(flt) insn to const bool:");
                    log_insn(insn);
                    int res = lval->fval != rval->fval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_BOOL && rval->which == CONST_BOOL) {
                    log_info("fold binary cmp_ne(bool) insn to const bool:");
                    log_insn(insn);
                    int res = lval->bval != rval->bval;
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_STR && rval->which == CONST_STR) {
                    log_info("fold binary cmp_ne(str) insn to const bool:");
                    log_insn(insn);
                    int res = lval->len != rval->len || memcmp(lval->sval, rval->sval, lval->len);
                    KlrValue *const_res = klr_const_bool(res, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if (lval->which == CONST_NONE && rval->which == CONST_NONE) {
                    log_info("fold binary cmp_ne(nil) insn to const bool:");
                    log_insn(insn);
                    KlrValue *const_res = klr_const_bool(0, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                } else if ((lval->which == CONST_NONE) != (rval->which == CONST_NONE)) {
                    // nil is only equal to nil: a known non-nil constant never is
                    log_info("fold binary cmp_ne(nil-mixed) insn to const bool:");
                    log_insn(insn);
                    KlrValue *const_res = klr_const_bool(1, fn->module);
                    replace_all_uses_with(const_res, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_UNARY_NEG:
        case OP_UNARY_NOT: {
            fold_unary_int(insn, fn->module);
            break;
        }

        case OP_LAND: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);

            ASSERT(lhs->ts == rhs->ts);
            ASSERT(insn_oper_ts(insn, 0) == bool_type_spec());

            // Short-circuiting
            if (klr_is_const(lhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                ASSERT(lval->which == CONST_BOOL);
                if (!lval->bval) {
                    log_info("[Short-circuiting] fold AND insn, the left is false:");
                    log_insn(insn);
                    // false && x -> false
                    KlrValue *res = klr_const_bool(0, fn->module);
                    replace_all_uses_with(res, (KlrValue *)insn);
                } else {
                    log_info("[Short-circuiting] fold AND insn, the left is true:");
                    log_insn(insn);
                    // true && x -> x
                    replace_all_uses_with(rhs, (KlrValue *)insn);
                }
            } else if (klr_is_const(rhs)) {
                KlrConst *rval = (KlrConst *)rhs;
                ASSERT(rval->which == CONST_BOOL);
                if (!rval->bval) {
                    log_info(
                        "[Short-circuiting] fold AND insn, the right is "
                        "false:");
                    log_insn(insn);
                    // x && false -> false
                    KlrValue *res = klr_const_bool(0, fn->module);
                    replace_all_uses_with(res, (KlrValue *)insn);
                } else {
                    log_info("[Short-circuiting] fold AND insn, the right is true:");
                    log_insn(insn);
                    // x && true -> x
                    replace_all_uses_with(lhs, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_LOR: {
            KlrValue *lhs = insn_oper_value(insn, 0);
            KlrValue *rhs = insn_oper_value(insn, 1);

            ASSERT(lhs->ts == rhs->ts);
            ASSERT(insn_oper_ts(insn, 0) == bool_type_spec());

            // Short-circuiting
            if (klr_is_const(lhs)) {
                KlrConst *lval = (KlrConst *)lhs;
                ASSERT(lval->which == CONST_BOOL);
                if (lval->bval) {
                    log_info("[Short-circuiting] fold OR insn, the left is true:");
                    log_insn(insn);
                    // true || x -> true
                    KlrValue *res = klr_const_bool(1, fn->module);
                    replace_all_uses_with(res, (KlrValue *)insn);
                } else {
                    log_info("[Short-circuiting] fold OR insn, the left is false:");
                    log_insn(insn);
                    // false || x -> x
                    replace_all_uses_with(rhs, (KlrValue *)insn);
                }
            } else if (klr_is_const(rhs)) {
                KlrConst *rval = (KlrConst *)rhs;
                ASSERT(rval->which == CONST_BOOL);
                if (rval->bval) {
                    log_info("[Short-circuiting] fold OR insn, the right is true:");
                    log_insn(insn);
                    // x || true -> true
                    KlrValue *res = klr_const_bool(1, fn->module);
                    replace_all_uses_with(res, (KlrValue *)insn);
                } else {
                    log_info("[Short-circuiting] fold OR insn, the right is false:");
                    log_insn(insn);
                    // x || false -> x
                    replace_all_uses_with(lhs, (KlrValue *)insn);
                }
            }
            break;
        }

        case OP_LNOT: {
            fold_lnot(insn, fn->module);
            break;
        }

        case OP_IR_SELECT: {
            KlrValue *cond = insn_oper_value(insn, 0);
            KlrValue *true_val = insn_oper_value(insn, 1);
            KlrValue *false_val = insn_oper_value(insn, 2);
            if (klr_is_const(cond)) {
                KlrConst *c = (KlrConst *)cond;
                ASSERT(c->which == CONST_BOOL);
                if (c->bval) {
                    log_info("[Short-circuiting] fold SELECT insn, condition is true:");
                    log_insn(insn);
                    replace_all_uses_with(true_val, (KlrValue *)insn);
                } else {
                    log_info("[Short-circuiting] fold SELECT insn, condition is false:");
                    log_insn(insn);
                    replace_all_uses_with(false_val, (KlrValue *)insn);
                }
            }
            break;
        }

        default: {
            break;
        }
    }

    return changed;
}

static int is_number_type(TypeSpec *ts)
{
    return ts && (ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16);
}

static int is_number_type_change(TypeSpec *dst, TypeSpec *src)
{
    return is_number_type(dst) && is_number_type(src) && !type_spec_equal_exact(dst, src);
}

static int do_propagate(KlrInsn *insn, KlrFunc *fn)
{
    KlrModule *m = fn->module;
    int changed = 0;
    OpCode op = insn->code;
    switch (op) {
        case OP_GLOBAL_SET: {
            KlrValue *gvar = insn_oper_value(insn, 0);
            ASSERT(gvar && (gvar->kind == KLR_VALUE_GLOBAL || gvar->kind == KLR_VALUE_EXT_GLOBAL));
            // an ext global is a KlrExtGlobal, which has no mutable/kval fields,
            // and its value lives in another module, unknown here
            if (gvar->kind != KLR_VALUE_GLOBAL) break;
            KlrGlobal *global = (KlrGlobal *)gvar;
            KlrValue *val = insn_oper_value(insn, 1);
            if (!global->mutable && klr_is_const(val) && type_allowed_to_prop(val->ts)) {
                log_info("record const value for global variable:");
                log_insn(insn);
                global->kval = (KlrConst *)val;
            }
            break;
        }

        case OP_GLOBAL_GET: {
            KlrValue *gvar = insn_oper_value(insn, 0);
            ASSERT(gvar && (gvar->kind == KLR_VALUE_GLOBAL || gvar->kind == KLR_VALUE_EXT_GLOBAL));
            if (gvar->kind != KLR_VALUE_GLOBAL) break;
            KlrGlobal *global = (KlrGlobal *)gvar;
            KlrConst *val = global->kval;
            // var a = 100
            // let b = a
            // Because `a` is mutable, we cannot propagate `a` to `b`
            // When `let c = b + 1`, `get_global 'b' is const, but val is null.
            if (!global->mutable && val && type_allowed_to_prop(val->ts)) {
                log_info("propagate const global variable:");
                log_insn(insn);
                if (replace_all_uses_with((KlrValue *)val, (KlrValue *)insn)) {
                    changed = 1;
                }
            }
            break;
        }

        case OP_MOVE: {
            // move is one of which doesn't have uses.
            /*
            These instructions, which include move, jmp, branch, return,
            set_global, and call_void, produce no SSA result value, so there are
            no values that could be used by other instructions and their
            use‑lists are empty.
            */
            ASSERT(!klr_is_used(insn));
            KlrValue *_dst = insn_oper_value(insn, 0);
            KlrValue *src = insn_oper_value(insn, 1);
            ASSERT(klr_is_local(_dst));
            KlrInsn *dst = (KlrInsn *)_dst;

            // A `var` source may be assigned again after this move. A `let` dst would be
            // replaced by it in the whole function, so it is not propagated:
            // `var y = a; let t = y; y = 5; return t` must return a. A `var` dst is recorded
            // as a copy below; when the source is written again (any move into a var, this
            // one included) the copies recorded of it are forgotten.
            if ((dst->flags & KLR_INSN_FLAGS_CONST) && klr_is_local(src) &&
                !(((KlrInsn *)src)->flags & KLR_INSN_FLAGS_CONST)) {
                log_info("no propagation from a mutable local to a let:");
                log_insn(insn);
                break;
            }
            if (!(dst->flags & KLR_INSN_FLAGS_CONST)) klr_kill_local_var_copies(insn->bb, dst);

            // a number moved into a local of another number type, e.g. 'let v int64 = int8(-5)'
            // or an inlined 'int64' parameter given an 'int8': propagating it would change the
            // type of the operations on the local, e.g. 'v + 1' would be an int8 add
            if (is_number_type_change(dst->ts, src->ts)) {
                log_info("no propagation of a number into a local of another number type:");
                log_insn(insn);
                if (!(dst->flags & KLR_INSN_FLAGS_CONST)) klr_clear_local_var(insn->bb, dst);
                break;
            }

            /*
             * Debug profile (-g): keep named lets alive for the debugger.
             * Forwarding a let's uses to its source leaves the local unused, so DCE
             * erases its declaration and the debug name table loses the name
             * (issue 168). Parameters, globals and var copies are unaffected.
             */
            if (simple_ra_enabled() && (dst->flags & KLR_INSN_FLAGS_CONST)) break;

            if (dst->flags & KLR_INSN_FLAGS_CONST) {
                // dst is let variable.
                if (type_allowed_to_prop(src->ts)) {
                    log_info("propagate const:");
                    log_insn(insn);
                    // dst is let: global propagation, no SSA needed
                    // if src is const, this is const propagation, otherwise this is
                    // copy propagation -> let x = (1,2); let z = x -> let z = (1,2) This
                    // handles both Constant Prop (x = 10) and Copy Prop (x = %0).
                    if (replace_uses_except_nil_unwrap(src, _dst)) {
                        changed = 1;
                    }
                } else if (klr_is_insn(src)) {
                    KlrInsn *src_insn = (KlrInsn *)src;
                    if (src_insn->code == OP_IR_LOCAL) {
                        // Special Case for Local Variable Forwarding: If the source is an
                        // OP_IR_LOCAL instruction, we can propagate it even if it's not marked as
                        // const. This is because OP_IR_LOCAL typically represents a local variable
                        // that is assigned from another variable or a parameter, and propagating
                        // it can enable further optimizations without risking unintended side
                        // effects, as the value is still effectively immutable within the function
                        // scope.
                        log_info("propagate non-const OP_IR_LOCAL to let variable:");
                        log_insn(insn);
                        if (replace_all_uses_with(src, _dst)) {
                            // Successfully propagated
                            changed = 1;
                        }
                    } else if ((src_insn->code == OP_MAKE_INTF ||
                                src_insn->code == OP_UPCAST_INTF) &&
                               src->use_count == 1) {
                        // Special Case for Interface Creation: If the source is an OP_MAKE_INTF
                        // or OP_UPCAST_INTF instruction with only one use, we can safely propagate
                        // it even if it's not a constant. This is because these instructions
                        // typically create a new interface value that is immutable after creation,
                        // and propagating it can enable further optimizations without risking
                        // unintended side effects.
                        log_info(
                            "propagate non-const OP_MAKE_INTF or OP_UPCAST_INTF to let variable:");
                        log_insn(insn);
                        if (replace_all_uses_with(src, _dst)) {
                            changed = 1;
                        }
                    }
                }
            } else {
                // dst is var: local propagation, only one basic block, no SSA
                // needed
                if (klr_is_const(src) && type_allowed_to_prop(src->ts)) {
                    log_info("update var local's const value in bb '%s'", klr_block_name(insn->bb));
                    log_insn(insn);
                    /* Record the latest constant value in the local BB map */
                    KlrBasicBlock *bb = insn->bb;
                    klr_update_local_var(bb, dst, src, insn);
                } else {
                    log_info(
                        "update var local's value in bb '%s' although it's "
                        "assigned a volatile value",
                        klr_block_name(insn->bb));
                    // Variable is assigned a volatile value, also update it
                    // This is var copy propagation, if src is not const, we can
                    // still propagate src to dst.
                    KlrBasicBlock *bb = insn->bb;
                    if (src->kind == KLR_VALUE_PARAM) {
                        // parameter is immutable, we can propagate it in func
                        // scope
                        klr_update_local_var(bb, dst, src, insn);
                    } else if (src->kind == KLR_VALUE_INSN) {
                        KlrInsn *_insn = (KlrInsn *)src;
                        if (_insn->flags & KLR_INSN_FLAGS_CONST) {
                            // src is const insn, we can propagate it in func
                            // scope
                            klr_update_local_var(bb, dst, src, insn);
                        } else {
                            if (_insn->bb == bb) {
                                // Only propagate if src is defined in the same
                                // basic block, otherwise it's not safe to
                                // propagate.
                                klr_update_local_var(bb, dst, src, insn);
                            } else {
                                klr_clear_local_var(bb, dst);
                            }
                        }
                    } else {
                        // do nothing for other kinds of values
                    }
                }
            }
            break;
        }

        case OP_IR_CAST: {
            KlrValue *src = insn_oper_value(insn, 0);
            if ((insn->error == 0) && klr_is_const(src)) {
                KlrConst *c = (KlrConst *)src;
                if (c->which == CONST_INT) {
                    log_info("fold int const cast insn:");
                    log_insn(insn);
                    double f = 0.0;
                    if (!check_int_const_cast_valid(insn, c, m, &f)) {
                        KlrValue *v;

                        if (type_is_any_or_opt_any(insn->ts)) {
                            // cast int to any(any?)
                            v = src;
                        } else if (insn->ts->kind == TYPE_FLOAT ||
                                   insn->ts->kind == TYPE_BFLOAT16) {
                            v = klr_const_float(f, insn->ts, fn->module);
                        } else {
                            int sign = insn->ts->int_flt_info.sign;
                            if (sign) {
                                v = klr_const_int(c->ival, insn->ts, fn->module);
                            } else {
                                v = klr_const_uint(c->ival, insn->ts, fn->module);
                            }
                        }

                        if (replace_all_uses_with(v, (KlrValue *)insn)) {
                            changed = 1;
                        }
                    }
                } else if (c->which == CONST_UINT) {
                    log_info("fold uint const cast insn:");
                    log_insn(insn);
                    double f = 0.0;
                    if (!check_uint_const_cast_valid(insn, c, m, &f)) {
                        KlrValue *v;

                        if (type_is_any_or_opt_any(insn->ts)) {
                            // cast uint to any(any?)
                            v = src;
                        } else if (insn->ts->kind == TYPE_FLOAT ||
                                   insn->ts->kind == TYPE_BFLOAT16) {
                            v = klr_const_float(f, insn->ts, fn->module);
                        } else {
                            int sign = insn->ts->int_flt_info.sign;
                            if (sign) {
                                v = klr_const_int(c->ival, insn->ts, fn->module);
                            } else {
                                v = klr_const_uint(c->ival, insn->ts, fn->module);
                            }
                        }

                        if (replace_all_uses_with(v, (KlrValue *)insn)) {
                            changed = 1;
                        }
                    }
                } else if (klr_const_is_float(c->which)) {
                    log_info("fold float const cast insn:");
                    log_insn(insn);
                    double f = 0.0;
                    int64_t iv = 0;
                    if (!check_float_const_cast_valid(insn, c, m, &f, &iv)) {
                        KlrValue *v;

                        if (type_is_any_or_opt_any(insn->ts)) {
                            // cast float to any(any?)
                            v = src;
                        } else if (insn->ts->kind == TYPE_FLOAT ||
                                   insn->ts->kind == TYPE_BFLOAT16) {
                            v = klr_const_float(f, insn->ts, fn->module);
                        } else {
                            int sign = insn->ts->int_flt_info.sign;
                            if (sign) {
                                v = klr_const_int(iv, insn->ts, fn->module);
                            } else {
                                v = klr_const_uint(iv, insn->ts, fn->module);
                            }
                        }

                        if (replace_all_uses_with(v, (KlrValue *)insn)) {
                            changed = 1;
                        }
                    }
                } else if (src->ts == insn->ts) {
                    // 'x!' with 'x' propagated to a non-nil constant, e.g. 'cast 'a' str to str'
                    log_info("fold unwrapping cast of non-nil const:");
                    log_insn(insn);
                    if (replace_all_uses_with(src, (KlrValue *)insn)) {
                        changed = 1;
                    }
                } else {
                    log_info("unsupported const cast for non-int/uint/float constant:");
                    log_insn(insn);
                }
            } else if ((insn->error == 0) && (klr_is_func(src) || klr_is_extfunc(src)) &&
                       type_spec_equal_exact(
                           klr_is_func(src) ? ((KlrFunc *)src)->proto : ((KlrExtFunc *)src)->proto,
                           insn->ts)) {
                // 'f!' with 'f' propagated to a function, which is never nil
                log_info("fold unwrapping cast of function:");
                log_insn(insn);
                if (replace_all_uses_with(src, (KlrValue *)insn)) {
                    changed = 1;
                }
            }
            break;
        }

        default: {
            break;
        }
    }

    return changed;
}

static int do_const_range_fold(KlrInsn *insn, KlrFunc *fn)
{
    if (insn->flags & KLR_INSN_FLAGS_DEAD) {
        return 0;
    }

    if (insn->code != OP_GET_FIELD) {
        return 0;
    }

    KlrValue *obj = insn_oper_value(insn, 0);
    if (!klr_is_const(obj)) {
        return 0;
    }

    KlrConst *range = (KlrConst *)obj;
    if (range->which != CONST_RANGE) {
        return 0;
    }

    KlrValue *fld = insn_oper_value(insn, 1);
    int idx;
    if (!strcmp(fld->name, "start")) {
        idx = 0;
    } else if (!strcmp(fld->name, "end")) {
        idx = 1;
    } else if (!strcmp(fld->name, "step")) {
        idx = 2;
    } else {
        return 0;
    }

    KlrValue *elem = vector_at(range->list, idx);
    replace_all_uses_with(elem, (KlrValue *)insn);
    log_info("fold range field access to const value.");
    insn->flags |= KLR_INSN_FLAGS_DEAD;
    return 0;
}

/*
 * A constant tuple read at a constant in-range index folds to the element. The items of
 * a CONST_TUPLE are immutable constants (is_immutable_const in irgen), so sharing them
 * is safe; a nested tuple element folds again on the next read. Out-of-range, negative
 * or dynamic indices stay untouched: the runtime keeps its indexing error and site.
 */
static int do_const_tuple_fold(KlrInsn *insn, KlrFunc *fn)
{
    if (insn->flags & KLR_INSN_FLAGS_DEAD) {
        return 0;
    }

    if (!insn_is(insn, OP_SEQ_GET)) {
        return 0;
    }

    KlrValue *obj = insn_oper_value(insn, 0);
    KlrValue *idx = insn_oper_value(insn, 1);
    if (!klr_is_const(obj) || !klr_is_const(idx)) {
        return 0;
    }

    KlrConst *tup = (KlrConst *)obj;
    KlrConst *ic = (KlrConst *)idx;
    if (tup->which != CONST_TUPLE || ic->which != CONST_INT) {
        return 0;
    }

    int64_t i = (int64_t)ic->ival;
    if (i < 0 || i >= tup->len) {
        return 0;
    }

    KlrValue *elem = vector_at(tup->list, (int)i);
    replace_all_uses_with(elem, (KlrValue *)insn);
    log_info("fold const tuple item access to const value.");
    insn->flags |= KLR_INSN_FLAGS_DEAD;
    return 1;
}

/*
The `let` variable is immutable, so it can be propagated.
This is a global constant propagation and no need SSA format.
It can be used to fold list/tuple/map/set literals, and also can be used to fold
const variables.

The `var` variable is mutable, so it can be propagated only one basic block
inside, and only for literal values. This is a local constant propagation and no
need SSA format. It can be used to fold list/tuple/map/set literals, and also
can be used to fold const variables. In one basic block, if there are many store
insns to the same variable, only the last store insn can be propagated, and the
previous store insns will be removed.
*/
int klr_const_copy_prop_pass(KlrFunc *fn, void *data)
{
    KlrModule *m = fn->module;
    int changed = 1;

    while (changed) {
        changed = 0;

        KlrBasicBlock *bb;
        basic_block_foreach(bb, fn) {
            klr_clear_local_var_map(bb);
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                changed |= do_propagate(insn, fn);
                changed |= do_fold(insn, fn);
                changed |= do_const_range_fold(insn, fn);
                changed |= do_const_tuple_fold(insn, fn);
            }
        }
    }

    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn, *next;
        insn_foreach_safe(insn, next, bb) {
            if (insn_is_dead(insn)) {
                ASSERT(insn->code == OP_MOVE || insn->code == OP_GET_FIELD ||
                       insn->code == OP_SEQ_GET || insn->code == OP_IR_PHI);
                klr_erase_insn(insn);
            }
        }
    }

    return 0;
}

#ifdef __cplusplus
}
#endif
