/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "listobj.h"
#include "abstract.h"
#include "buffer.h"
#include "gc.h"
#include "rangeobj.h"
#include "safepoint.h"
#include "shadowstack.h"
#include "tupleobj.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LIST_MINIMUM_CAPACITY 4

/*
 * gh-153: backing growth copies in polled chunks so a stop-the-world handshake
 * never waits for a whole multi-MB memcpy. 4096 TValues is 64 KB, far above
 * GC_SMALL_MAX, so a chunk-poll only fires on large (zeroed) allocations: slots
 * beyond the copied prefix read as nil (TAG_NIL == 0) and the marker skips them.
 */
#define LIST_POLL_CHUNK 4096

/*
 * Layout: the elements are array[start, end), with 0 <= start <= end <= capacity, all absolute
 * slots of `array`. A step-1 slice is a view sharing `array` with its source, its capacity set
 * to its own end, so growing a view always moves it to a private array instead of writing over
 * the source's slots.
 */

/* make room for `extra` more elements after end; a new array is compacted to start at 0. The old
   array is left to the GC, a view may still share it. */
static void expand_capacity(ListObject *list, size_t extra)
{
    if (list->end + extra <= list->capacity) return;

    size_t count = list->end - list->start;
    size_t need = count + extra;
    size_t capacity =
        list->capacity > LIST_MINIMUM_CAPACITY ? list->capacity : LIST_MINIMUM_CAPACITY;
    while (capacity < need) {
        capacity *= 2;
    }

    TValue *array = NULL;
    kl_gc_protect(&list, &array);

    array = gc_alloc_values((int)capacity);
    /*
     * gh-153: root the unpublished array (above) and poll between chunks; every
     * copied ref stays live in the old array until the publish, so a mid-copy
     * stop loses nothing.
     */
    TValue *src = list->array + list->start;
    for (size_t i = 0; i < count; i += LIST_POLL_CHUNK) {
        size_t chunk = count - i;
        if (chunk > LIST_POLL_CHUNK) chunk = LIST_POLL_CHUNK;
        memcpy(array + i, src + i, chunk * sizeof(TValue));
        kl_safepoint_poll();
    }
    /* shade the old array (a view may still share it) and publish the new one */
    gc_wb_store_ptr(list, (void **)&list->array, array);
    list->start = 0;
    list->end = count;
    list->capacity = capacity;
}

void kl_list_append(Object *ob, TValue item)
{
    ASSERT(IS_LIST(ob));
    ListObject *list = (ListObject *)ob;

    kl_gc_protect_value(item);

    expand_capacity(list, 1);
    /* in-capacity append may overwrite a shared view's slot (C2): barrier */
    gc_wb_values_store(list->array, &list->array[list->end], item);
    list->end++;
}

void kl_list_prepend(Object *ob, TValue item)
{
    ASSERT(IS_LIST(ob));
    ListObject *list = (ListObject *)ob;

    kl_gc_protect_value(item);

    expand_capacity(list, 1);
    TValue *base = list->array + list->start;
    size_t n = list->end - list->start;
    /* shift the window right (shade the destination range), then place item */
    gc_wb_values_move(list->array, base + 1, base, n);
    gc_wb_values_store(list->array, base, item);
    list->end++;
}

/* General-purpose TValue equality, mirroring the VM's OP_EQ layering:
 * value types compare by payload; everything else dispatches __eq__.
 * Only reached for homogeneous typed lists, so mixed-tag fall-through
 * to the slot call assumes the object implements Equatable.
 */
static TValue list_item_equal(TValue *a, TValue *b)
{
    if (is_int(a) && is_int(b)) return bool_value(a->ival == b->ival);
    if (is_uint(a) && is_uint(b)) return bool_value((uint64_t)a->ival == (uint64_t)b->ival);
    if (is_float(a) && is_float(b)) return bool_value(a->fval == b->fval);
    if (is_bool(a) && is_bool(b)) return bool_value(a->ival == b->ival);
    if (is_nil(a) && is_nil(b)) return bool_value(true);
    if (is_nil(a) || is_nil(b)) return bool_value(false);
    return kl_call_cmp(a, b, SLOT_EQ);
}

/* pub func __contains__(v T) bool */
static TValue _list_contains(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    TValue *target = args;

    for (size_t i = list->start; i < list->end; ++i) {
        TValue eq = list_item_equal(target, list->array + i);
        if (is_error(&eq)) return error_value;
        if (to_bool(&eq)) return bool_value(true);
    }

    return bool_value(false);
}

/* pub func index(value T, start = 0, end = -1) int */
static TValue _list_index(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 3);

    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    size_t n = list->end - list->start;
    if (end < 0 || (uint64_t)end > n) end = (int64_t)n;
    if (start < 0) start = 0;
    if ((uint64_t)start > n) start = (int64_t)n;

    TValue *target = args;

    for (int64_t i = start; i < end; ++i) {
        TValue eq = list_item_equal(target, list->array + list->start + i);
        if (is_error(&eq)) return error_value;
        if (to_bool(&eq)) return int64_value(i);
    }

    return int64_value(-1);
}

/* pub func count(value T, start = 0, end = -1) int */
static TValue _list_count(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 3);

    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    size_t n = list->end - list->start;
    if (end < 0 || (uint64_t)end > n) end = (int64_t)n;
    if (start < 0) start = 0;
    if ((uint64_t)start > n) start = (int64_t)n;

    TValue *target = args;
    int64_t count = 0;

    for (int64_t i = start; i < end; ++i) {
        TValue eq = list_item_equal(target, list->array + list->start + i);
        if (is_error(&eq)) return error_value;
        if (to_bool(&eq)) count++;
    }

    return int64_value(count);
}

static TValue _list_append(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    if (list->end + 1 > list->capacity) expand_capacity(list, 1);
    /* in-capacity append may overwrite a shared view's slot (C2): barrier */
    gc_wb_values_store(list->array, &list->array[list->end], args[0]);
    list->end++;
    return no_value;
}

static TValue _list_pop(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    int64_t n = (int64_t)(list->end - list->start); /* logical length */
    if (n == 0) {
        raise_exc_str("pop from empty list");
        return error_value;
    }

    int64_t index = kl_arg_int64(0);
    if (index < 0) index += n; /* normalize negative index */
    if (index < 0 || index >= n) {
        raise_exc_str("pop index out of range");
        return error_value;
    }

    TValue *base = list->array + list->start; /* window base */

    if (index == 0) {
        /* pop head: O(1), advance start */
        return list->array[list->start++];
    }

    if (index == n - 1) {
        /* pop tail: O(1), shrink end */
        return list->array[--list->end];
    }

    /* pop middle: read value, shift tail left, shrink end */
    TValue value = base[index];
    gc_wb_values_move(list->array, base + index, base + index + 1, (size_t)(n - 1 - index));
    list->end--;
    return value;
}

static TValue _list_copy(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 2);

    int64_t n = (int64_t)(list->end - list->start);
    int64_t start = to_int64(&args[0]);
    int64_t end = to_int64(&args[1]);

    /* negative defaults: start < 0 → 0, end < 0 → n ("to end") */
    if (start < 0) start = 0;
    if (end < 0) end = n;

    /* clamp to [0, n] */
    if (start > n) start = n;
    if (end > n) end = n;
    if (start > end) start = end;

    int64_t len = end - start;
    if (len == 0) return obj_value(kl_new_list());

    TValue *src = list->array + list->start + start;
    Object *copy = kl_list_from_array(src, len);
    return obj_value(copy);
}

static TValue _list_len(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    return int64_value(list->end - list->start);
}

static TValue _list_empty(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 0);
    return bool_value(list->end == list->start);
}

static TValue _list_fmt(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    Formatter *fmt = kl_arg_fmt(0);

    buf_write_char(&fmt->buf, '[');
    for (size_t i = list->start; i < list->end; ++i) {
        if (i > list->start) {
            buf_write_str(&fmt->buf, ", ");
        }
        kl_call_fmt(list->array + i, fmt);
    }
    buf_write_char(&fmt->buf, ']');

    return no_value;
}

static TValue _list_extend(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);
    Object *ob = kl_arg_obj(0);

    if (IS_LIST(ob)) {
        ListObject *other = (ListObject *)ob;
        int m = other->end - other->start;
        if (m <= 0) return no_value;
        /* `other` may be `list` itself, so read its array after growing */
        expand_capacity(list, m);
        gc_wb_values_move(list->array, list->array + list->end, other->array + other->start, m);
        list->end += m;
        return no_value;
    }

    if (IS_TUPLE(ob)) {
        TupleObject *other = (TupleObject *)ob;
        int m = TUPLE_SIZE(other);
        if (m <= 0) return no_value;
        expand_capacity(list, m);
        gc_wb_values_move(list->array, list->array + list->end, TUPLE_ITEMS(other), m);
        list->end += m;
        return no_value;
    }

    if (IS_RANGE(ob)) {
        RangeObject *other = (RangeObject *)ob;
        int64_t len;
        if (!kl_range_len(other, &len)) return error_value;
        if (len <= 0) return no_value;
        expand_capacity(list, len);
        for (int64_t i = 0; i < len; ++i) {
            int64_t value;
            if (!kl_range_index(other, i, &value)) return error_value;
            gc_wb_values_store(list->array, &list->array[list->end], int64_value(value));
            list->end++;
        }
        return no_value;
    }

    if (kl_is_seq(ob)) {
        TValue len = kl_call_len(args);
        if (is_error(&len)) return error_value;
        int64_t m = to_int64(&len);

        ASSERT(m >= 0);
        expand_capacity(list, m);

        for (int64_t i = 0; i < m; ++i) {
            TValue idx = int64_value(i);
            TValue item = kl_call_get_item(args, &idx);
            if (is_error(&item)) return error_value;
            gc_wb_values_store(list->array, &list->array[list->end], item);
            list->end++;
        }
        return no_value;
    }

    if (kl_is_iter(ob)) {
        TValue it = kl_call_iter(args, 1);
        if (is_error(&it)) return error_value;

        kl_gc_protect_value(it);

        while (1) {
            expand_capacity(list, 1);
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            gc_wb_values_store(list->array, &list->array[list->end], item);
            list->end++;
        }

        return no_value;
    }

    raise_exc_str("list.extend unreachable!");
    return error_value;
}

/* pub func __iadd__(seq Iterable[T]) list[T] */
static TValue _list_iadd(TValue *self, TValue *args, int nargs)
{
    TValue r = _list_extend(self, args, nargs);
    if (is_error(&r)) return error_value;
    return *self;
}

/* a negative index counts from the end, like pop/delete; -1 if out of range */
static int64_t list_norm_index(ListObject *list, TValue *arg)
{
    int64_t n = (int64_t)(list->end - list->start);
    int64_t index = to_int64(arg);
    if (index < 0) index += n;
    return (index < 0 || index >= n) ? -1 : index;
}

static TValue _list_getitem(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    int64_t index = list_norm_index(list, args);

    if (index < 0) {
        raise_exc_str("list index out of range");
        return error_value;
    }
    return list->array[list->start + index];
}

static TValue _list_setitem(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    int64_t index = list_norm_index(list, args);

    if (index < 0) {
        raise_exc_str("list index out of range");
        return error_value;
    }
    gc_wb_values_store(list->array, &list->array[list->start + index], args[1]);
    return no_value;
}

static Object *list_slice(ListObject *list, SliceObject *slice)
{
    ASSERT(slice->step.ival != 0);

    int64_t start = slice->start.ival;
    int64_t end = slice->end.ival;
    int64_t step = slice->step.ival;

    size_t n = list->end - list->start;
    slice_adjust(&start, &end, step, n);

    // step == 1, return shared view of the original list
    if (step == 1) {
        if (end <= start) {
            return kl_new_list();
        }
        Object *obj = kl_new_list();
        ListObject *sub = (ListObject *)obj;
        sub->array = list->array;
        sub->start = list->start + (size_t)start;
        sub->end = list->start + (size_t)end;
        sub->capacity = sub->end;
        return obj;
    }

    // step != 1, copy elements to a new array
    size_t count;
    if (step > 0) {
        count = (end > start) ? (size_t)((end - start + step - 1) / step) : 0;
    } else {
        count = (start > end) ? (size_t)((start - end - step - 1) / (-step)) : 0;
    }
    if (count == 0) {
        return kl_new_list();
    }

    TValue *arr = gc_alloc_values((int)count);
    size_t j = 0;
    if (step > 0) {
        for (int64_t i = start; i < end; i += step) {
            arr[j++] = list->array[list->start + (size_t)i];
        }
    } else {
        for (int64_t i = start; i > end; i += step) {
            arr[j++] = list->array[list->start + (size_t)i];
        }
    }

    kl_gc_protect(&arr);

    Object *obj = kl_new_list();
    ListObject *sub = (ListObject *)obj;
    sub->array = arr;
    sub->start = 0;
    sub->end = count;
    sub->capacity = count;
    return obj;
}

static TValue _list_getslice(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);
    SliceObject *slice = kl_arg_slice(0);
    return obj_value(list_slice(list, slice));
}

static TValue _list_set_slice(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 2);
    SliceObject *slice = kl_arg_slice(0);
    Object *iter = kl_arg_obj(1);

    ASSERT(slice->step.ival != 0);

    int64_t start = slice->start.ival;
    int64_t end = slice->end.ival;
    int64_t step = slice->step.ival;

    int64_t n = list->end - list->start;
    int r = slice_adjust(&start, &end, step, n);
    if (r < 0) {
        raise_exc_str("list.set_slice: index out of range");
        return error_value;
    }

    if (r == 0) return no_value;

    int64_t slots = slice_count(start, end, step);
    TValue *dst_base = list->array + list->start;

    if (IS_LIST(iter)) {
        ListObject *rhs = (ListObject *)iter;
        int64_t m = rhs->end - rhs->start;
        int64_t count = MIN(m, slots);
        TValue *src_base = rhs->array + rhs->start;

        if (step == 1) {
            if (count) gc_wb_values_move(list->array, dst_base + start, src_base, count);
        } else {
            int64_t i = start;
            for (int64_t j = 0; j < count; ++j, i += step) {
                gc_wb_values_store(list->array, &dst_base[i], src_base[j]);
            }
        }
        return no_value;
    }

    if (IS_RANGE(iter)) {
        RangeObject *rhs = (RangeObject *)iter;
        int64_t m;
        if (!kl_range_len(rhs, &m)) return error_value;

        int64_t count = MIN(m, slots);

        int64_t i = start;
        for (int64_t j = 0; j < count; ++j, i += step) {
            int64_t value;
            if (!kl_range_index(rhs, (int64_t)j, &value)) return error_value;
            gc_wb_values_store(list->array, &dst_base[i], int64_value(value));
        }

        return no_value;
    }

    if (IS_TUPLE(iter)) {
        TupleObject *rhs = (TupleObject *)iter;
        int64_t m = TUPLE_SIZE(rhs);
        int64_t count = MIN(m, slots);
        TValue *src_base = TUPLE_ITEMS(rhs);

        if (step == 1) {
            if (count) gc_wb_values_move(list->array, dst_base + start, src_base, count);
        } else {
            int64_t i = start;
            for (int64_t j = 0; j < count; ++j, i += step) {
                gc_wb_values_store(list->array, &dst_base[i], src_base[j]);
            }
        }
        return no_value;
    }

    if (kl_is_seq(iter)) {
        TValue len = kl_call_len(args + 1);
        if (is_error(&len)) return error_value;

        int64_t m = (int64_t)to_int64(&len);
        int64_t count = MIN(m, slots);

        /* the user's __getitem__ may change the list: re-read the window per item */
        int64_t i = start;
        for (int64_t j = 0; j < count; ++j, i += step) {
            TValue idx = int64_value((int64_t)j);
            TValue item = kl_call_get_item(args + 1, &idx);
            if (is_error(&item)) return error_value;
            if (i >= (int64_t)(list->end - list->start)) break;
            gc_wb_values_store(list->array, &list->array[list->start + i], item);
        }

        return no_value;
    }

    if (kl_is_iter(iter)) {
        TValue it = kl_call_iter(args + 1, 1);
        if (is_error(&it)) return error_value;

        kl_gc_protect_value(it);

        int64_t i = start;
        for (int64_t j = 0; j < slots; ++j, i += step) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            if (i >= (int64_t)(list->end - list->start)) break;
            gc_wb_values_store(list->array, &list->array[list->start + i], item);
        }

        return no_value;
    }

    raise_exc_str("list.set_slice unreachable!");
    return error_value;
}

/* pub func insert(index int, value T) */
static TValue _list_insert(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 2);

    int64_t index = kl_arg_int64(0);
    TValue value = args[1];

    int64_t n = list->end - list->start;
    if (index < 0 || index > n) {
        raise_exc_str("list insert index out of range");
        return error_value;
    }

    /* expand_capacity may move the array, so compute base afterwards. */
    expand_capacity(list, 1);
    TValue *base = list->array + list->start;

    /* Shift [idx, n) one slot to the right, then place the new value. */
    gc_wb_values_move(list->array, base + index + 1, base + index, n - index);
    gc_wb_values_store(list->array, &base[index], value);
    list->end++;
    return no_value;
}

/* pub func remove(value T) */
static TValue _list_remove(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    TValue *target = args + 0;
    int64_t n = list->end - list->start;
    TValue *base = list->array + list->start;

    int64_t found = n;
    for (int64_t i = 0; i < n; ++i) {
        TValue eq = list_item_equal(target, base + i);
        if (is_error(&eq)) return error_value;
        if (to_bool(&eq)) {
            found = i;
            break;
        }
    }

    if (found == n) {
        raise_exc_str("list.remove(x): x not in list");
        return error_value;
    }

    /* Shift the tail one slot to the left to overwrite the removed element. */
    gc_wb_values_move(list->array, base + found, base + found + 1, n - found - 1);
    list->end--;
    return no_value;
}

/* pub func delete(start int, end int? = nil) */
static TValue _list_delete(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 2);

    int64_t n = (int64_t)(list->end - list->start);

    /* Negative `start` counts from the end, like pop/__getitem__ */
    int64_t start = kl_arg_int64(0);
    if (start < 0) start += n;

    /* Panic if `start` is out of bounds */
    if (start < 0 || start > n) {
        raise_exc_str("list delete: start out of bounds");
        return error_value;
    }

    /* nil end means "to the end of the list" */
    int64_t end = is_nil(&args[1]) ? n : kl_arg_int64(1);
    if (end < 0) end += n;

    /* An empty range (start >= end) is a no-op */
    if (end <= start) return no_value;

    /* Clamp `end` to the current length */
    if (end > n) end = n;

    /* Remove [start, end) by shifting the rest down, inside the window */
    TValue *base = list->array + list->start;
    /* shade the whole removed range first: the shift's destination may be shorter */
    gc_wb_shade(list->array, base + start, end - start);
    gc_wb_values_move(list->array, base + start, base + end, (size_t)(n - end));
    list->end -= (end - start);
    return no_value;
}

/* pub func clear() */
static TValue _list_clear(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 0);

    /* Drop the array: a view still sharing it must not see later appends. */
    gc_wb_store_ptr(list, (void **)&list->array, NULL);
    list->capacity = 0;
    list->end = list->start = 0;
    return no_value;
}

/* pub func reverse() */
static TValue _list_reverse(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 0);

    int64_t n = list->end - list->start;
    if (n < 2) return no_value; /* empty / single: nothing to swap (and guards underflow) */

    TValue *base = list->array + list->start;
    for (int64_t i = 0, j = n - 1; i < j; ++i, --j) {
        TValue tmp = base[i];
        gc_wb_values_store(list->array, &base[i], base[j]);
        gc_wb_values_store(list->array, &base[j], tmp);
    }
    return no_value;
}

/* Is this value a number - any int/uint width, any float width, or a bool? */
static bool is_number(TValue *v) { return is_int(v) || is_uint(v) || is_float(v) || is_bool(v); }

/* A number as a double; only meaningful for int/uint/float/bool values. */
static double num_as_float(TValue *v)
{
    if (is_float(v)) return v->fval;
    if (is_uint(v)) return (double)(uint64_t)v->ival;
    return (double)v->ival; /* int of any width, or a bool */
}

/* Numeric `<` across widths and signedness, the way CPython compares numbers. */
static bool number_less(TValue *a, TValue *b)
{
    if (is_float(a) || is_float(b)) return num_as_float(a) < num_as_float(b);
    if (is_uint(a) && is_uint(b)) return (uint64_t)a->ival < (uint64_t)b->ival;
    if (!is_uint(a) && !is_uint(b)) return a->ival < b->ival;

    /* one signed, one unsigned: an unsigned above INT64_MAX is the larger one */
    TValue *u = is_uint(a) ? a : b;
    TValue *s = is_uint(a) ? b : a;
    int64_t uv = (int64_t)(uint64_t)u->ival; /* negative when it exceeds INT64_MAX */
    bool u_lt_s = uv < 0 ? false : (uv < s->ival);
    bool s_lt_u = uv < 0 ? true : (s->ival < uv);
    return (u == a) ? u_lt_s : s_lt_u;
}

/* General-purpose TValue ordering, mirroring list_item_equal's layering up to a
 * point: numbers compare by payload, two objects of one type dispatch __lt__.
 */
static TValue list_item_less(TValue *a, TValue *b)
{
    if (is_number(a) && is_number(b)) return bool_value(number_less(a, b));

    TypeObject *ta = kl_typeof(a);
    TypeObject *tb = kl_typeof(b);

    /* Two objects of one type order through __lt__. Anything else is what
     * CPython rejects with a TypeError, and the native __lt__ of e.g. str
     * asserts on a foreign argument, so the slot is not dispatched. */
    if (ta != tb || !ta->slots[SLOT_LT]) {
        raise_exc_fmt("'<' not supported between instances of '%s' and '%s'", ta->name, tb->name);
        return error_value;
    }

    return kl_call_cmp(a, b, SLOT_LT); /* a user __lt__ may raise here */
}

/* Merge the two adjacent sorted runs base[0..n1) and base[n1..n1+n2) into dst.
 * An element is taken from the right-hand run only when it must come first,
 * which keeps the merge stable; `reverse` flips which pair is compared.
 */
static TValue merge_runs(TValue *base, size_t n1, size_t n2, TValue *dst, bool reverse)
{
    size_t i = 0, j = n1, k = 0;

    while (i < n1 && j < n1 + n2) {
        TValue *lhs = reverse ? base + i : base + j;
        TValue *rhs = reverse ? base + j : base + i;
        TValue lt = list_item_less(lhs, rhs);
        if (is_error(&lt)) return error_value;
        if (to_bool(&lt)) {
            dst[k++] = base[j++];
        } else {
            dst[k++] = base[i++];
        }
    }

    while (i < n1) dst[k++] = base[i++];
    while (j < n1 + n2) dst[k++] = base[j++];
    return no_value;
}

/* pub func sort(reverse = false) */
static TValue _list_sort(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    size_t n = list->end - list->start;
    if (n < 2) return no_value; /* empty / single: already sorted */

    if (n > (size_t)INT_MAX / sizeof(TValue)) {
        raise_exc_str("list is too large to sort");
        return error_value;
    }

    bool reverse = kl_arg_bool(0);
    TValue *base = list->array + list->start;
    TValue *tmp = malloc((n * sizeof(TValue)));
    TValue ret = no_value;

    /* Bottom-up merge sort: O(n log n), stable, and no recursion to overflow. */
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t i = 0; i < n; i += 2 * width) {
            size_t n1 = (n - i) < width ? (n - i) : width;
            size_t n2 = (n - i - n1) < width ? (n - i - n1) : width;
            ret = merge_runs(base + i, n1, n2, tmp + i, reverse);
            if (is_error(&ret)) {
                /* a user __lt__ raised: the list is left partly reordered */
                free(tmp);
                return ret;
            }
        }
        gc_wb_values_move(list->array, base, tmp, n);
    }

    free(tmp);
    return no_value;
}

/* pub func __add__(seq list[T]) list[T] */
static TValue _list_add(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs == 1);

    ListObject *other = kl_arg_obj_as(0, list_type);

    int64_t n = list->end - list->start;   /* self logical length */
    int64_t m = other->end - other->start; /* seq  logical length */

    /* fresh 0-based result: one allocation, two memcpys, no shared backing */
    Object *res = kl_new_list();
    ListObject *out = (ListObject *)res;
    expand_capacity(out, n + m);
    if (n > 0) memcpy(out->array, list->array + list->start, n * sizeof(TValue));
    if (m > 0) memcpy(out->array + n, other->array + other->start, m * sizeof(TValue));
    out->end = n + m;
    return obj_value(res);
}

/*
 * `__init__(args ...T)`: the elements arrive flattened in the call slots, so the
 * backing array is allocated once and filled with a single memcpy. `self` comes
 * from `new @list`, which zeroes it into a valid empty list.
 */
static TValue _list_init(TValue *self, TValue *args, int nargs)
{
    ListObject *list = SELF_AS(list_type);
    ASSERT(nargs >= 0);

    if (nargs > 0) {
        expand_capacity(list, nargs);
        memcpy(list->array, args, sizeof(TValue) * nargs);
        list->end = nargs;
    }
    return no_value;
}

static MethodDef list_methods[] = {
    { "__init__", _list_init },
    { "len", _list_len },
    { "empty", _list_empty },
    { "__getitem__", _list_getitem },
    { "__setitem__", _list_setitem },
    { "__contains__", _list_contains },
    { "index", _list_index },
    { "count", _list_count },
    { "__getslice__", _list_getslice },
    { "__setslice__", _list_set_slice },
    { "append", _list_append },
    { "pop", _list_pop },
    { "copy", _list_copy },
    { "fmt", _list_fmt },
    { "extend", _list_extend },
    { "insert", _list_insert },
    { "remove", _list_remove },
    { "delete", _list_delete },
    { "clear", _list_clear },
    { "reverse", _list_reverse },
    { "sort", _list_sort },
    { "__add__", _list_add },
    { "__iadd__", _list_iadd },
    { NULL },
};

/* the array is a VALUES block: the GC scans all its slots, a view's window included */
static void _list_mark(Object *obj)
{
    ListObject *list = (ListObject *)obj;
    gc_mark(list->array);
}

/* pub class list[T] : MutableSequence[T] { ... } */
TypeObject list_type = {
    ._type = &type_type,
    .name = "list",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(ListObject),
    .methdefs = list_methods,
    ._mark = _list_mark,
};

Object *kl_new_list(void)
{
    ListObject *list = gc_alloc_obj(list);
    INIT_OBJECT_HEAD(list, &list_type, 0);
    list->start = 0;
    list->end = 0;
    list->capacity = 0;
    list->array = NULL;
    return (Object *)list;
}

Object *kl_list_from_array(TValue *items, int size)
{
    ListObject *list = (ListObject *)kl_new_list();
    if (size <= 0) return (Object *)list;
    expand_capacity(list, size);
    memcpy(list->array, items, sizeof(TValue) * size);
    list->end = size;
    return (Object *)list;
}

/* a perm list for the const pool, a template only copied from, never changed; its items must
   be perm (or values) too */
Object *kl_list_from_array_perm(TValue *items, int size)
{
    ListObject *list = gc_alloc_perm_obj(list, 0);
    INIT_OBJECT_HEAD(list, &list_type, 0);
    list->start = 0;
    list->end = 0;
    list->capacity = 0;
    list->array = NULL;
    if (size > 0) {
        list->array = gc_alloc_perm_values(size);
        memcpy(list->array, items, sizeof(TValue) * size);
        list->end = size;
        list->capacity = size;
    }
    return (Object *)list;
}

#ifdef __cplusplus
}
#endif
