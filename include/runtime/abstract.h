/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_ABSTRACT_H_
#define _KOALA_ABSTRACT_H_

/* Abstract object layer (CPython's abstract.h): generic operations on any
 * TValue (eq/hash/iter/get_item/add/...), dispatched through the type's slots
 * or an intf itab, regardless of the concrete type.
 */

#include "excobj.h"
#include "modobj.h"
#include "slotid.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void _incr_stack_top(KoalaState *ks)
{
    int max_call_args = ks->cf->code->cs.max_call_args;
    ks->stack_top += max_call_args;
    /* issue 158: the GC scan bound moves from old top + M to new top + M;
     * [old top + M, new top + M) may hold stale references of returned
     * frames whose objects are already swept: nil them (TAG_NIL == 0).
     * Clamp to the stack end: the slot call itself never writes there. */
    TValue *old_end = ks->stack_top;
    TValue *new_end = ks->stack_top + max_call_args;
    if (new_end > ks->stack_limit) new_end = ks->stack_limit;
    if (new_end > old_end) memset(old_end, 0, sizeof(TValue) * (new_end - old_end));
}

static inline void _decr_stack_top(KoalaState *ks)
{
    int max_call_args = ks->cf->code->cs.max_call_args;
    ks->stack_top -= max_call_args;
}

static inline TValue kl_call_cfunc(Object *code, TValue *args, int nargs)
{
    ASSERT(IS_CFUNC(code));
    CFuncObject *cfunc = (CFuncObject *)code;
    Object *owner = cfunc->owner;
    if (IS_MODULE(owner) || cfunc->not_impl) {
        TValue fn_val = obj_value(code);
        return cfunc->func(&fn_val, args, nargs);
    }

    ASSERT(IS_TYPE(owner, &type_type));
    ASSERT(!cfunc->not_impl);
    if (cfunc->is_static) {
        /* static native method: caller passes no 'self', pass the owner type as self */
        TValue tp_val = obj_value(owner);
        return cfunc->func(&tp_val, args, nargs);
    }
    ASSERT(nargs >= 1);
    return cfunc->func(args, args + 1, nargs - 1);
}

static inline TValue kl_call_slot(TValue *args, int nargs, int slotid)
{
    ASSERT(slotid < SLOT_MAX);

    TValue *self = &args[0];
    TypeObject *tp = kl_typeof(self);
    ASSERT(tp);

    Object *fn = tp->slots[slotid];
    if (!fn) {
        raise_exc_fmt("%s: slot %d is not implmented", tp->name, slotid);
        return error_value;
    }

    TValue ret;

    KoalaState *ks = __ks();

    // TODO: when load module, need to call slot func

    if (ks->cf) _incr_stack_top(ks);

    if (IS_CFUNC(fn)) {
        ret = kl_call_cfunc(fn, args, nargs);
    } else {
        ASSERT(ks->cf && IS_CODE(fn));
        ret = kl_call_code(fn, args, nargs);
    }

    if (ks->cf) _decr_stack_top(ks);

    return ret;
}

static inline Object *_get_intf_func(TValue *intf, int func_idx)
{
    ASSERT(is_intf(intf));
    IntfTable *itab = intf->itab;
    ASSERT(itab);
    ASSERT(func_idx >= 0 && func_idx < itab->num_funcs);
    return itab->methods[func_idx];
}

static inline TValue kl_call_intf(TValue *args, int nargs, int intf_idx)
{
    ASSERT(nargs >= 1);
    TValue *self = &args[0];
    Object *fn = _get_intf_func(self, intf_idx);
    if (!fn) {
        raise_exc_fmt("intf %d is not implemented", intf_idx);
        return error_value;
    }

    if (IS_CFUNC(fn)) {
        return kl_call_cfunc(fn, args, nargs);
    } else {
        ASSERT(IS_CODE(fn));
        return kl_call_code(fn, args, nargs);
    }
}

static inline TValue kl_call_cmp(TValue *a, TValue *b, int slot)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, slot);
}

static inline TValue kl_call_eq(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_EQ); }
static inline TValue kl_call_ne(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_NE); }
static inline TValue kl_call_lt(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_LT); }
static inline TValue kl_call_le(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_LE); }
static inline TValue kl_call_gt(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_GT); }
static inline TValue kl_call_ge(TValue *a, TValue *b) { return kl_call_cmp(a, b, SLOT_GE); }

/* Hash `val` through its SLOT_HASH. On success stores the hash in *out and
 * returns no_value. A user-defined hash() may raise, in which case the slot
 * call yields error_value: return it untouched so the caller can propagate,
 * and leave *out alone. Never feed an error value to to_int64() -- it asserts
 * on the int/uint tag and would abort instead of propagating. */
static inline TValue kl_call_hash(TValue *val, unsigned int *out)
{
    TValue ret = kl_call_slot(val, 1, SLOT_HASH);
    if (is_error(&ret)) return ret;
    *out = (unsigned int)to_int64(&ret);
    return no_value;
}

static inline void kl_call_fmt(TValue *obj, Formatter *fmt)
{
    TValue args[] = { *obj, obj_value(fmt) };
    kl_call_slot(args, 2, SLOT_FMT);
}

static inline TValue kl_call_iter(TValue *obj, int64_t step)
{
    TValue args[] = { *obj, int64_value(step) };
    return kl_call_slot(args, 2, SLOT_ITER);
}

static inline TValue kl_call_next(TValue *obj) { return kl_call_slot(obj, 1, SLOT_NEXT); }

static inline TValue kl_call_len(TValue *obj) { return kl_call_slot(obj, 1, SLOT_LEN); }

static inline TValue kl_call_get_item(TValue *obj, TValue *index)
{
    TValue args[] = { *obj, *index };
    return kl_call_slot(args, 2, SLOT_GET_ITEM);
}

static inline TValue kl_call_set_item(TValue *obj, TValue *index, TValue *value)
{
    TValue args[] = { *obj, *index, *value };
    return kl_call_slot(args, 3, SLOT_SET_ITEM);
}

static inline TValue kl_call_contains(TValue *obj, TValue *item)
{
    TValue args[] = { *obj, *item };
    return kl_call_slot(args, 2, SLOT_CONTAINS);
}

static inline TValue kl_call_get_slice(TValue *obj, TValue *slice)
{
    TValue args[] = { *obj, *slice };
    return kl_call_slot(args, 2, SLOT_GET_SLICE);
}

static inline TValue kl_call_set_slice(TValue *obj, TValue *slice, TValue *value)
{
    TValue args[] = { *obj, *slice, *value };
    return kl_call_slot(args, 3, SLOT_SET_SLICE);
}

static inline TValue kl_call_add(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_ADD);
}

static inline TValue kl_call_sub(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_SUB);
}

static inline TValue kl_call_mul(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_MUL);
}

static inline TValue kl_call_div(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_DIV);
}

static inline TValue kl_call_mod(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_MOD);
}

static inline TValue kl_call_neg(TValue *a)
{
    TValue args[] = { *a };
    return kl_call_slot(args, 1, SLOT_NEG);
}

static inline TValue kl_call_bit_lshift(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_SHL);
}

static inline TValue kl_call_bit_rshift(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_SHR);
}

static inline TValue kl_call_bit_and(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_BIT_AND);
}

static inline TValue kl_call_bit_or(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_BIT_OR);
}

static inline TValue kl_call_bit_xor(TValue *a, TValue *b)
{
    TValue args[] = { *a, *b };
    return kl_call_slot(args, 2, SLOT_BIT_XOR);
}

static inline TValue kl_call_bit_not(TValue *a)
{
    TValue args[] = { *a };
    return kl_call_slot(args, 1, SLOT_BIT_NOT);
}

static inline Object *kl_to_str(TValue *val)
{
    TValue s = kl_call_slot(val, 1, SLOT_STR);
    return to_obj(&s);
}

static inline int kl_is_seq(Object *self)
{
    TypeObject *tp = OB_TYPE(self);
    ASSERT(tp);
    if (tp->slots[SLOT_GET_ITEM] && tp->slots[SLOT_LEN]) return 1;
    return 0;
}

static inline int kl_is_iter(Object *self)
{
    TypeObject *tp = OB_TYPE(self);
    ASSERT(tp);
    if (tp->slots[SLOT_ITER]) return 1;
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_ABSTRACT_H_ */
