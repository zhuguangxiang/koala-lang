/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "rangeobj.h"
#include "excobj.h"
#include "gc.h"
#include "listobj.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

int kl_range_len(RangeObject *range, int64_t *out)
{
    int64_t start = to_int64(&range->start);
    int64_t end = to_int64(&range->end);
    int64_t step = to_int64(&range->step);

    if (step == 0) {
        raise_exc("range step cannot be zero");
        return 0;
    }

    bool forward = (step > 0);

    if (forward) {
        if (start >= end) {
            *out = 0;
            return 1;
        }

        *out = (end - start + step - 1) / step;
    } else {
        if (start <= end) {
            *out = 0;
            return 1;
        }

        *out = (start - end - step - 1) / -step;
    }

    return 1;
}

int kl_range_index(RangeObject *range, int64_t index, int64_t *out)
{
    int64_t len;

    if (!kl_range_len(range, &len)) return 0;

    if (index < 0 || index >= len) {
        raise_exc("range index out of range");
        return 0;
    }

    int64_t start = to_int64(&range->start);
    int64_t step = to_int64(&range->step);

    *out = start + index * step;
    return 1;
}

static TValue _range_len(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    RangeObject *range = SELF_AS(range_type);
    int64_t start = to_int64(&range->start);
    int64_t end = to_int64(&range->end);
    int64_t step = to_int64(&range->step);

    int64_t len;
    if (!kl_range_len(range, &len)) return error_value;
    return int64_value(len);
}

static TValue _range_empty(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    RangeObject *range = SELF_AS(range_type);
    int64_t start = to_int64(&range->start);
    int64_t end = to_int64(&range->end);
    int64_t step = to_int64(&range->step);

    int64_t len;
    if (!kl_range_len(range, &len)) return error_value;
    return bool_value(len == 0);
}

static TValue _range_index(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 3);
    RangeObject *range = SELF_AS(range_type);
    int64_t value = to_int64(args + 0);
    int64_t win_start = to_int64(args + 1);
    int64_t win_end = to_int64(args + 2);

    int64_t len;
    if (!kl_range_len(range, &len)) return error_value;

    int64_t start = to_int64(&range->start);
    int64_t step = to_int64(&range->step);

    /*
     * Normalize the search window to valid positions [0, len]. A negative
     * end (the default -1) means "search to the end of the range".
     */
    if (win_end < 0) win_end = len;
    if (win_start < 0) win_start = 0;
    if (win_start > len) win_start = len;
    if (win_end > len) win_end = len;

    /*
     * value is present at position pos when value == start + pos * step,
     * so pos == (value - start) / step. Reject values on the wrong side of
     * start first, then do the subtraction in uint64 so a large gap wraps
     * modulo 2^64 instead of overflowing signed int64 (such a gap yields
     * pos >= len and is rejected below). step is non-zero here.
     */
    uint64_t diff;
    uint64_t ustep;
    if (step > 0) {
        if (value < start) return int64_value(-1);
        diff = (uint64_t)value - (uint64_t)start;
        ustep = (uint64_t)step;
    } else {
        if (value > start) return int64_value(-1);
        diff = (uint64_t)start - (uint64_t)value;
        ustep = -(uint64_t)step;
    }

    if (diff % ustep != 0) return int64_value(-1);

    uint64_t pos = diff / ustep;
    if (pos >= (uint64_t)len) return int64_value(-1);
    if (pos < (uint64_t)win_start || pos >= (uint64_t)win_end) {
        return int64_value(-1);
    }

    return int64_value((int64_t)pos);
}

static TValue _range_get_item(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    RangeObject *range = SELF_AS(range_type);
    int64_t start = to_int64(&range->start);
    int64_t end = to_int64(&range->end);
    int64_t step = to_int64(&range->step);
    int64_t index = to_int64(&args[0]);

    TValue len_val = _range_len(self, NULL, 0);
    int64_t len = to_int64(&len_val);
    if (index < 0) {
        index += len;
    }

    if (index < 0 || index >= len) {
        raise_exc("range index out of range");
        return error_value;
    }

    return int64_value(start + index * step);
}

static TValue _range_count(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 3);

    /*
     * Range elements are unique, so the count is 1 when the value is present
     * in the window and 0 otherwise. Reuse the index search.
     */
    TValue idx = _range_index(self, args, nargs);
    if (is_error(&idx)) return error_value;

    if (to_int64(&idx) != -1) return int64_value(1);
    return int64_value(0);
}

static TValue _range_contains(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);

    /* Membership over the whole range: search [0, end) through index. */
    TValue window[3] = { args[0], int64_value(0), int64_value(-1) };
    TValue idx = _range_index(self, window, 3);
    if (is_error(&idx)) return error_value;

    return bool_value(to_int64(&idx) != -1);
}

static TValue _range_getslice(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    RangeObject *range = SELF_AS(range_type);
    SliceObject *slice = kl_arg_slice(0);

    int64_t start = to_int64(&slice->start);
    int64_t end = to_int64(&slice->end);
    int64_t step = to_int64(&slice->step);

    if (step == 0) {
        raise_exc_str("step cannot be zero");
        return error_value;
    }

    int64_t len;
    if (!kl_range_len(range, &len)) return error_value;

    int r = slice_adjust(&start, &end, step, len);
    if (r < 0) {
        raise_exc_str("invalid slice");
        return error_value;
    }

    int64_t rstart = to_int64(&range->start);
    int64_t rstep = to_int64(&range->step);

    /*
     * The slice selects positions start, start+step, ... (count of them).
     * The element at position i is rstart + i*rstep, so the sub-range is
     *   new_start = rstart + start*rstep
     *   new_step  = rstep * step
     *   new_end   = new_start + count*new_step
     * which yields exactly count elements for either step sign. An empty
     * slice (r == 0) gives count == 0 and new_end == new_start.
     */
    int64_t count = slice_count(start, end, step);
    int64_t new_start = rstart + start * rstep;
    int64_t new_step = rstep * step;
    int64_t new_end = new_start + count * new_step;

    RangeObject *sub = gc_alloc_obj(sub);
    INIT_OBJECT_HEAD(sub, &range_type, 3);
    sub->start = int64_value(new_start);
    sub->end = int64_value(new_end);
    sub->step = int64_value(new_step);
    return obj_value(sub);
}

static TValue _range_to_list(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    RangeObject *range = SELF_AS(range_type);

    int64_t len;
    if (!kl_range_len(range, &len)) return error_value;

    int64_t start = to_int64(&range->start);
    int64_t step = to_int64(&range->step);

    /*
     * Materialize the elements into a fresh list, mirroring _hashset_to_list.
     * The list is held only in a C local across the appends (which may grow
     * the backing array and collect), so root it for the whole loop. The
     * elements are immediate integers, not GC references.
     */
    Object *list = kl_new_list();
    kl_gc_protect(&list);
    for (int64_t i = 0; i < len; i++) {
        kl_list_append(list, int64_value(start + i * step));
    }
    return obj_value(list);
}

static MethodDef range_methods[] = {
    { "len", _range_len },
    { "empty", _range_empty },
    { "__getitem__", _range_get_item },
    { "__getslice__", _range_getslice },
    { "__contains__", _range_contains },
    { "index", _range_index },
    { "count", _range_count },
    { "to_list", _range_to_list },
    { NULL },
};

TypeObject range_type = {
    ._type = &type_type,
    .name = "range",
    .flags = TP_FLAGS_CLASS,
    .methdefs = range_methods,
};

static Object *range_init(RangeObject *x, TValue *items)
{
    int64_t step = to_int64(&items[2]);
    if (step == 0) {
        panic("range step cannot be zero");
    }

    INIT_OBJECT_HEAD(x, &range_type, 3);

    x->start = items[0];
    x->end = items[1];
    x->step = items[2];

    return (Object *)x;
}

/* a perm range for the const pool */
Object *kl_new_perm_range(TValue *items)
{
    RangeObject *x = gc_alloc_perm_obj(x, 0);
    return range_init(x, items);
}

#ifdef __cplusplus
}
#endif
