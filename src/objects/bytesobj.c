/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#define _GNU_SOURCE // memrchr
#include "bytesobj.h"
#include <string.h>
#include "abstract.h"
#include "buffer.h"
#include "gc.h"
#include "hashmap.h"
#include "listobj.h"
#include "shadowstack.h"
#include "tupleobj.h"

#ifdef __cplusplus
extern "C" {
#endif

static TValue _bytes_len(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);
    return int64_value(bytes->size);
}

/* Bytes printed in full before the output is shortened with "...". */
#define BYTES_FMT_MAX 64

static TValue _bytes_fmt(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);
    const char *base = (const char *)bytes->data + bytes->offset;
    int64_t size = bytes->size;

    ASSERT(nargs == 1);
    Formatter *fmt = kl_arg_obj_as(0, fmt_type);

    /* Every byte is shown, embedded NULs included, until the output gets long
     * enough to drown the terminal. Past that point the head is printed, then
     * "...", and the real size is appended, so a shortened value can never be
     * mistaken for a short one. Escaping keeps it valid single-line text. */
    buf_write_str(&fmt->buf, "b\"");
    if (size > BYTES_FMT_MAX) {
        escape_nstr(base, BYTES_FMT_MAX, &fmt->buf);
        buf_write_str(&fmt->buf, "...\" (");
        buf_write_int64_str(&fmt->buf, size);
        buf_write_str(&fmt->buf, " bytes)");
    } else {
        escape_nstr(base, (int)size, &fmt->buf);
        buf_write_str(&fmt->buf, "\"");
    }

    return no_value;
}

static TValue _bytes_init(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    int64_t size = kl_arg_int64(0);
    if (size < 0) {
        raise_exc_str("bytes size must be non-negative");
        return error_value;
    }

    void *data = gc_alloc_bytes(size ? size : 1);
    bytes->data = (uint8_t *)data;
    bytes->offset = 0;
    bytes->size = size;
    return no_value;
}

static TValue _bytes_index(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    uint8_t value = kl_arg_uint8(0);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;
    if (start >= end) return int64_value(-1);

    void *ptr = memchr(base + start, value, end - start);
    if (ptr) {
        return int64_value((uint8_t *)ptr - base);
    } else {
        return int64_value(-1);
    }
}

static TValue _bytes_rindex(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    uint8_t value = kl_arg_uint8(0);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;
    if (start >= end) return int64_value(-1);

    void *ptr = memrchr(base + start, value, end - start);
    if (ptr) {
        return int64_value((uint8_t *)ptr - base);
    } else {
        return int64_value(-1);
    }
}

static TValue _bytes_count(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    uint8_t value = kl_arg_uint8(0);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;

    int count = 0;
    for (int64_t i = start; i < end; ++i) {
        if (base[i] == value) count++;
    }
    return int64_value(count);
}

static TValue _bytes_copy(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    Object *src = to_obj(&args[0]);
    ASSERT(src && IS_BYTES(src));
    BytesObject *src_bytes = (BytesObject *)src;

    int64_t src_start = kl_arg_int64(1);
    int64_t src_end = kl_arg_int64(2);
    if (src_end < 0) src_end = src_bytes->size;
    if (src_start < 0) src_start = 0;
    if (src_end > src_bytes->size) src_end = src_bytes->size;

    int64_t len = src_end - src_start;
    if (len < 0) len = 0;
    if (len > bytes->size) return int64_value(-1);

    memmove(bytes->data + bytes->offset, src_bytes->data + src_bytes->offset + src_start, len);
    return int64_value(len);
}

static TValue _bytes_copy_str(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    StringObject *src = kl_arg_obj_as(0, str_type);
    int64_t src_start = kl_arg_int64(1);
    int64_t src_end = kl_arg_int64(2);
    if (src_end < 0) src_end = STR_LEN(src);
    if (src_start < 0) src_start = 0;
    if (src_end > (int64_t)STR_LEN(src)) src_end = (int64_t)STR_LEN(src);

    int64_t len = src_end - src_start;
    if (len < 0) len = 0;
    if (len > bytes->size) return int64_value(-1);

    memmove(bytes->data + bytes->offset, STR_BUF(src) + src_start, len);
    return int64_value(len);
}

static TValue _bytes_fill(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    uint8_t value = kl_arg_uint8(0);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;
    if (start >= end) return no_value;

    memset(bytes->data + bytes->offset + start, value, end - start);
    return no_value;
}

static TValue _bytes_zero(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    int64_t start = kl_arg_int64(0);
    int64_t end = kl_arg_int64(1);

    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;
    if (start >= end) return no_value;

    memset(bytes->data + bytes->offset + start, 0, end - start);
    return no_value;
}

static TValue _bytes_view(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    int64_t start = kl_arg_int64(0);
    int64_t end = kl_arg_int64(1);

    /* Clamp like fill/zero/index: a negative start clamps to 0 and any
     * negative end extends to the end; never assert on out-of-range args. */
    int64_t size = bytes->size;
    if (start < 0) start = 0;
    if (end < 0) end = size;
    if (end > size) end = size;
    if (start > size) start = size;
    if (start > end) start = end;

    BytesObject *view_bytes = gc_alloc_obj(view_bytes);
    INIT_OBJECT_HEAD(view_bytes, &bytes_type, 0);
    view_bytes->offset = bytes->offset + start;
    view_bytes->size = end - start;
    view_bytes->data = bytes->data;
    return obj_value((Object *)view_bytes);
}

static TValue _bytes_tostr(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);
    const char *base = (const char *)bytes->data + bytes->offset;
    return obj_value(kl_new_nstr((char *)base, bytes->size));
}

static const char hex_digits[] = "0123456789abcdef";

/* pub func to_hex(sep str = "", bytes_per_sep int = 1) str */
static TValue _bytes_to_hex(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    Object *sep_obj = kl_arg_obj_as(0, str_type);
    int64_t per = kl_arg_int64(1);

    const char *sep_buf = STR_BUF(sep_obj);
    size_t sep_len = STR_LEN(sep_obj);

    const uint8_t *in = bytes->data + bytes->offset;
    size_t n = bytes->size;

    /* a separator after every `group` bytes, counted from the right when `per` > 0 and from the
     * left when `per` < 0; none without a sep or with `per` == 0 */
    uint64_t group = 0;
    if (sep_len > 0 && per != 0) group = per > 0 ? (uint64_t)per : (uint64_t)(-(per + 1)) + 1;
    size_t nseps = (group && n > 0) ? (n - 1) / group : 0;

    if (n > INT32_MAX / 2 || (nseps && sep_len > (INT32_MAX - n * 2) / nseps)) {
        raise_exc_str("to_hex: bytes too large");
        return error_value;
    }
    size_t out_len = n * 2 + nseps * sep_len;

    char *out = malloc(out_len ? out_len : 1);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        out[o++] = hex_digits[in[i] >> 4];
        out[o++] = hex_digits[in[i] & 0x0f];
        if (group && i + 1 < n) {
            size_t done = per > 0 ? n - (i + 1) : i + 1;
            if (done % group == 0) {
                memcpy(out + o, sep_buf, sep_len);
                o += sep_len;
            }
        }
    }
    ASSERT(o == out_len);

    Object *res = kl_new_nstr(out, out_len);
    free(out);
    return obj_value(res);
}

static int _hex_value(uint8_t c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int _is_ascii_space(uint8_t c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/* pub static func from_hex(s str) bytes */
static TValue _bytes_from_hex(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    Object *so = kl_arg_obj_as(0, str_type);
    const uint8_t *in = (const uint8_t *)STR_BUF(so);
    size_t n = STR_LEN(so);

    uint8_t *out = malloc(n / 2 + 1);
    size_t i = 0, o = 0;
    while (i < n) {
        /* whitespace is skipped between bytes only, never between the two digits */
        if (_is_ascii_space(in[i])) {
            i++;
            continue;
        }

        int hi = _hex_value(in[i]);
        size_t bad = i;
        if (hi >= 0) {
            bad = i + 1;
            int lo = i + 1 < n ? _hex_value(in[i + 1]) : -1;
            if (lo >= 0) {
                out[o++] = (uint8_t)(hi * 16 + lo);
                i += 2;
                continue;
            }
        }

        free(out);
        raise_exc_fmt("non-hexadecimal number found in from_hex() arg at position %zu", bad);
        return error_value;
    }

    Object *res = kl_bytes_from_data(out, (uint32_t)o);
    free(out);
    return obj_value(res);
}

/* pub static func from_bytes(src bytes) bytes */
static TValue _bytes_from_bytes(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    Object *so = kl_arg_obj_as(0, bytes_type);
    BytesObject *src = (BytesObject *)so;

    /* Fresh 0-based copy, never a view of `src`: writing to it must not touch
     * the source. An empty source yields the shared `b""`. This is also how a
     * bytes literal is materialized: the const-pool template stays read-only. */
    Object *out = kl_bytes_from_data(src->data + src->offset, src->size);
    return obj_value(out);
}

static TValue _bytes_getitem(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    int64_t index = kl_arg_int64(0);
    if (!(index >= 0 && index < bytes->size)) {
        raise_exc_str("bytes index out of range");
        return error_value;
    }
    return uint8_value(bytes->data[bytes->offset + index]);
}

static TValue _bytes_setitem(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    int64_t index = kl_arg_int64(0);
    if (!(index >= 0 && index < bytes->size)) {
        raise_exc_str("bytes index out of range");
        return error_value;
    }

    uint8_t value = kl_arg_uint8(1);
    bytes->data[bytes->offset + index] = value;
    return no_value;
}

/* pub func __contains__(value uint8 | bytes) bool */
static TValue _bytes_contains(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;

    /* A `bytes` operand is a sub-sequence search, anything else is a single
     * byte value, so `b"bc" in bs` and `97 in bs` both work. An empty
     * sub-sequence is contained in every byte array, including an empty one. */
    if (is_ref(args) && IS_BYTES(args->obj)) {
        BytesObject *sub = (BytesObject *)args->obj;
        int64_t sub_size = sub->size;
        if (sub_size == 0) return bool_value(true);
        if (sub_size > size) return bool_value(false);

        uint8_t *sub_data = sub->data + sub->offset;
        for (int64_t i = 0; i + sub_size <= size; ++i) {
            if (memcmp(base + i, sub_data, (size_t)sub_size) == 0) return bool_value(true);
        }
        return bool_value(false);
    }

    uint8_t value = kl_arg_uint8(0);
    for (int64_t i = 0; i < size; ++i) {
        if (base[i] == value) return bool_value(true);
    }
    return bool_value(false);
}

static TValue _bytes_getslice(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    SliceObject *slice = kl_arg_obj_as(0, slice_type);
    int64_t start = to_int64(&slice->start);
    int64_t end = to_int64(&slice->end);
    int64_t step = to_int64(&slice->step);

    if (step == 0) {
        raise_exc_str("step cannot be zero");
        return error_value;
    }

    int r = slice_adjust(&start, &end, step, bytes->size);
    if (r < 0) {
        raise_exc_str("invalid slice");
        return error_value;
    }

    if (r == 0) {
        return obj_value(kl_new_bytes(0));
    }

    if (step == 1) {
        /* zero-copy view; offset composes with the parent so views of
         * views address the right range */
        BytesObject *view = gc_alloc_obj(view);
        INIT_OBJECT_HEAD(view, &bytes_type, 0);
        view->offset = bytes->offset + start;
        view->size = end - start;
        view->data = bytes->data;
        return obj_value((Object *)view);
    }

    /* stepped slice: copy the selected bytes out, mirroring str's general path */
    int64_t count = slice_count(start, end, step);
    BytesObject *res = (BytesObject *)kl_new_bytes((uint32_t)count);
    int64_t idx = start;
    for (int64_t i = 0; i < count; i++) {
        res->data[i] = bytes->data[bytes->offset + idx];
        idx += step;
    }
    return obj_value((Object *)res);
}

static TValue _bytes_setslice(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    SliceObject *slice = kl_arg_obj_as(0, slice_type);
    int64_t start = to_int64(&slice->start);
    int64_t end = to_int64(&slice->end);
    int64_t step = to_int64(&slice->step);

    if (step == 0) {
        raise_exc_str("step cannot be zero");
        return error_value;
    }

    int r = slice_adjust(&start, &end, step, bytes->size);
    if (r < 0) {
        raise_exc_str("invalid slice");
        return error_value;
    }

    BytesObject *value = kl_arg_obj_as(1, bytes_type);
    int64_t count = (r == 0) ? 0 : slice_count(start, end, step);
    if (value->size != count) {
        raise_exc_fmt("bytes slice length mismatch: %d != %d", (int)value->size, (int)count);
        return error_value;
    }
    if (count == 0) return no_value;

    if (step == 1) {
        memmove(bytes->data + bytes->offset + start, value->data + value->offset, count);
    } else {
        int64_t idx = start;
        for (int64_t i = 0; i < count; i++) {
            bytes->data[bytes->offset + idx] = value->data[value->offset + i];
            idx += step;
        }
    }

    return no_value;
}

/* pub func __add__(rhs bytes) bytes */
static TValue _bytes_add(TValue *self, TValue *args, int nargs)
{
    Object *lhs = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    Object *rhs = kl_arg_obj_as(0, bytes_type);

    /* Fresh 0-based result: one allocation and two memcpys, never a view of
     * either operand, which is exactly what `a + b` promises. Because `bytes`
     * is fixed-size there is deliberately no __iadd__: `a += b` rebinds `a`
     * to this new object instead of growing `a` in place. */
    Object *out = kl_new_bytes(BYTES_SIZE(lhs) + BYTES_SIZE(rhs));

    uint8_t *dst = BYTES_DATA(out);
    uint8_t *src = BYTES_DATA(lhs) + BYTES_OFFSET(lhs);
    size_t size = BYTES_SIZE(lhs);

    memcpy(dst, src, size);

    dst += size;
    src = BYTES_DATA(rhs) + BYTES_OFFSET(rhs);
    size = BYTES_SIZE(rhs);

    memcpy(dst, src, size);

    return obj_value(out);
}

/* pub func __mul__(n int) bytes */
static TValue _bytes_mul(TValue *self, TValue *args, int nargs)
{
    Object *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    int64_t n = kl_arg_int64(0);

    /* `b * n` repeats the bytes, like `str * n`. A non-positive `n` yields the
     * shared empty bytes, so `b"ab" * 0` allocates nothing. */
    if (n <= 0) {
        return obj_value(kl_new_bytes(0));
    }

    uint32_t size = BYTES_SIZE(bytes);

    /* Compare before multiplying so a huge `n` cannot overflow the product. */
    if (size > 0 && (uint64_t)n > (uint64_t)UINT32_MAX / size) {
        raise_exc_fmt("bytes size overflow: %u * %ld", size, (long)n);
        return error_value;
    }

    int64_t total = (int64_t)size * n;

    /* Fresh 0-based result copied `n` times, never a view of the operand. */
    Object *out = kl_new_bytes((uint32_t)total);

    uint8_t *dst = BYTES_DATA(out);
    uint8_t *src = BYTES_DATA(bytes) + BYTES_OFFSET(bytes);

    for (int64_t i = 0; i < n; i++) {
        memcpy(dst, src, size);
        dst += size;
    }

    return obj_value(out);
}

/* Append one part of a join to `buf`, preceded by the separator unless it is
 * the first part. The element type is checked by the compiler (`Iterable[bytes]`
 * is the declared parameter type), so a non-`bytes` part is a type error at
 * compile time and only asserted here. */
static void _join_append(Buffer *buf, BytesObject *sep, TValue *item, int64_t index)
{
    Object *bytes = to_obj(item);
    ASSERT(IS_BYTES(bytes));

    if (index > 0) {
        char *data = (char *)BYTES_DATA(sep) + BYTES_OFFSET(sep);
        buf_write_nstr(buf, data, BYTES_SIZE(sep));
    }

    char *data = (char *)BYTES_DATA(bytes) + BYTES_OFFSET(bytes);
    buf_write_nstr(buf, data, (int)BYTES_SIZE(bytes));
}

/* Append the parts of a `list` to `buf`, with `sep` between them. */
static int _join_list(Buffer *buf, BytesObject *sep, Object *ob)
{
    /* Number of parts appended so far, which decides where the separators go. */
    int64_t index = 0;
    int len = kl_list_len(ob);

    for (int i = 0; i < len; i++) {
        TValue *v = kl_list_get(ob, i);
        _join_append(buf, sep, v, index++);
    }

    return 0;
}

/* Append the parts of a `tuple` to `buf`, with `sep` between them. */
static int _join_tuple(Buffer *buf, BytesObject *sep, Object *ob)
{
    /* Number of parts appended so far, which decides where the separators go. */
    int64_t index = 0;
    int len = (int)TUPLE_SIZE(ob);

    for (int i = 0; i < len; i++) {
        TValue *v = TUPLE_ITEMS(ob) + i;
        _join_append(buf, sep, v, index++);
    }

    return 0;
}

/* Append a `Sequence[bytes]` to `buf`, read index by index through `len()` and
 * `[i]`, which avoids allocating an iterator for a random-access sequence.
 * Return 0 on success, or -1 with an exception raised if the sequence failed. */
static int _join_seq(Buffer *buf, BytesObject *sep, TValue *seq)
{
    TValue count = kl_call_len(seq);
    if (is_error(&count)) return -1;
    int64_t len = to_int64(&count);

    /* Number of parts appended so far, which decides where the separators go. */
    int64_t index = 0;

    for (int64_t i = 0; i < len; i++) {
        TValue idx = int64_value(i);
        TValue part = kl_call_get_item(seq, &idx);
        if (is_error(&part)) return -1;
        _join_append(buf, sep, &part, index++);
    }

    return 0;
}

/* Append an `Iterable[bytes]` that is not a sequence to `buf`, drained through
 * `iter()` and `next()`, which yields nil at the end. Return 0 on success, or
 * -1 with an exception raised if the iterable failed. */
static int _join_iter(Buffer *buf, BytesObject *sep, TValue *seq)
{
    TValue it = kl_call_iter(seq, 1);
    if (is_error(&it)) return -1;

    /* Number of parts appended so far, which decides where the separators go. */
    int64_t index = 0;

    for (;;) {
        TValue part = kl_call_next(&it);
        if (is_error(&part)) return -1;
        if (is_nil(&part)) break;
        _join_append(buf, sep, &part, index++);
    }

    return 0;
}

/* pub func join(seq Iterable[bytes]) bytes */
static TValue _bytes_join(TValue *self, TValue *args, int nargs)
{
    BytesObject *sep = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    Object *seq = to_obj(args);

    /* The parts are copied once into a growing buffer and once more into the
     * fixed-size result, whose length is therefore known before it is built:
     * no pre-pass to sum the sizes. Joining nothing yields `b""`.
     */
    BUF(buf);

    int ret = 0;

    if (IS_LIST(seq)) {
        /* Fast path: a `list` keeps its elements in a contiguous array. */
        ret = _join_list(&buf, sep, seq);
    } else if (IS_TUPLE(seq)) {
        ret = _join_tuple(&buf, sep, seq);
    } else if (kl_is_seq(seq)) {
        ret = _join_seq(&buf, sep, args);
    } else if (kl_is_iter(seq)) {
        ret = _join_iter(&buf, sep, args);
    } else {
        UNREACHABLE();
    }

    if (ret < 0) {
        FINI_BUF(buf);
        return error_value;
    }

    /* `kl_bytes_from_data` copies the buffer, so `buf` is released below. An
     * empty join is the shared `b""`: no part was written, so the buffer may be
     * empty as well. */
    Object *out = kl_bytes_from_data((uint8_t *)BUF_STR(buf), BUF_LEN(buf));

    FINI_BUF(buf);
    return obj_value(out);
}

static TValue _bytes_eq(TValue *self, TValue *args, int nargs)
{
    BytesObject *lhs = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    BytesObject *rhs = kl_arg_obj_as(0, bytes_type);
    if (lhs->size != rhs->size) return bool_value(false);

    int r = memcmp(lhs->data + lhs->offset, rhs->data + rhs->offset, lhs->size);
    return bool_value(r == 0);
}

static TValue _bytes_ne(TValue *self, TValue *args, int nargs)
{
    TValue v = _bytes_eq(self, args, nargs);
    return bool_value(v.ival == 0);
}

/* Lexicographic order over the bytes themselves: memcmp on the common prefix,
 * then the shorter operand sorts first. memcmp compares as `unsigned char`, so
 * 0xff is the largest byte, which is what binary protocols expect. `__eq__` is
 * separate because it can shortcut on a size mismatch. */
#define DEFINE_BYTES_CMP_CODE(op) \
    do { \
        BytesObject *lhs = SELF_AS(bytes_type); \
        ASSERT(nargs == 1); \
        BytesObject *rhs = kl_arg_obj_as(0, bytes_type); \
        int64_t n = lhs->size < rhs->size ? lhs->size : rhs->size; \
        int r = memcmp(lhs->data + lhs->offset, rhs->data + rhs->offset, n); \
        if (r == 0) r = (lhs->size > rhs->size) - (lhs->size < rhs->size); \
        return bool_value(r op 0); \
    } while (0)

/* pub func __lt__(rhs bytes) bool */
static TValue _bytes_lt(TValue *self, TValue *args, int nargs) { DEFINE_BYTES_CMP_CODE(<); }

/* pub func __le__(rhs bytes) bool */
static TValue _bytes_le(TValue *self, TValue *args, int nargs) { DEFINE_BYTES_CMP_CODE(<=); }

/* pub func __gt__(rhs bytes) bool */
static TValue _bytes_gt(TValue *self, TValue *args, int nargs) { DEFINE_BYTES_CMP_CODE(>); }

/* pub func __ge__(rhs bytes) bool */
static TValue _bytes_ge(TValue *self, TValue *args, int nargs) { DEFINE_BYTES_CMP_CODE(>=); }

static TValue _bytes_hash(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);
    unsigned int hash = mem_hash(bytes->data + bytes->offset, bytes->size);
    return int64_value(hash);
}

static TValue _bytes_index_bytes(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    BytesObject *sub = kl_arg_obj_as(0, bytes_type);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;

    int64_t sub_size = sub->size;
    if (sub_size == 0) return int64_value(start <= end ? start : -1);
    if (start + sub_size > end) return int64_value(-1);

    uint8_t *sub_data = sub->data + sub->offset;
    for (int64_t i = start; i + sub_size <= end; ++i) {
        if (memcmp(base + i, sub_data, sub_size) == 0) return int64_value(i);
    }
    return int64_value(-1);
}

static TValue _bytes_rindex_bytes(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    BytesObject *sub = kl_arg_obj_as(0, bytes_type);
    int64_t start = kl_arg_int64(1);
    int64_t end = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    if (end < 0) end = size;
    if (start < 0) start = 0;
    if (end > size) end = size;

    int64_t sub_size = sub->size;
    if (sub_size == 0) return int64_value(start <= end ? end : -1);
    if (start + sub_size > end) return int64_value(-1);

    uint8_t *sub_data = sub->data + sub->offset;
    for (int64_t i = end - sub_size; i >= start; --i) {
        if (memcmp(base + i, sub_data, sub_size) == 0) return int64_value(i);
    }
    return int64_value(-1);
}

static TValue _bytes_starts_with(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    BytesObject *prefix = kl_arg_obj_as(0, bytes_type);

    if (prefix->size > bytes->size) return bool_value(false);
    int r = memcmp(bytes->data + bytes->offset, prefix->data + prefix->offset, prefix->size);
    return bool_value(r == 0);
}

static TValue _bytes_ends_with(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 1);
    BytesObject *suffix = kl_arg_obj_as(0, bytes_type);

    if (suffix->size > bytes->size) return bool_value(false);
    int r = memcmp(bytes->data + bytes->offset + (bytes->size - suffix->size),
                   suffix->data + suffix->offset, suffix->size);
    return bool_value(r == 0);
}

static TValue _bytes_replace(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 3);
    BytesObject *old = kl_arg_obj_as(0, bytes_type);
    BytesObject *neu = kl_arg_obj_as(1, bytes_type);
    int64_t limit = kl_arg_int64(2);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    int64_t old_size = old->size;
    int64_t new_size = neu->size;

    /* `count` defaults to -1, meaning "every occurrence"; 0 replaces nothing. */
    if (old_size == 0 || limit == 0) {
        Object *res = kl_bytes_from_data(base, (uint32_t)size);
        return obj_value(res);
    }

    uint8_t *old_data = old->data + old->offset;
    uint8_t *new_data = neu->data + neu->offset;

    /* Number of replacements to perform, capped at `limit` and counted on
     * non-overlapping matches left to right, so `b"aaa".replace(b"a", b"b", 2)`
     * leaves the third byte alone. */
    int64_t count = 0;
    for (int64_t i = 0; i + old_size <= size && (limit < 0 || count < limit);) {
        if (memcmp(base + i, old_data, old_size) == 0) {
            count++;
            i += old_size;
        } else {
            i++;
        }
    }

    if (count == 0) {
        Object *res = kl_bytes_from_data(base, (uint32_t)size);
        return obj_value(res);
    }

    int64_t out_size = size + count * (new_size - old_size);
    uint8_t *out = malloc(out_size);
    int64_t oi = 0;

    /* Replacements left to make, which keeps this pass and the counting pass in
     * agreement without a second cap check on `limit`. */
    int64_t left = count;
    for (int64_t i = 0; i < size;) {
        if (left > 0 && i + old_size <= size && memcmp(base + i, old_data, old_size) == 0) {
            if (new_size > 0) memcpy(out + oi, new_data, new_size);
            oi += new_size;
            i += old_size;
            left--;
        } else {
            out[oi++] = base[i++];
        }
    }

    Object *res = kl_bytes_from_data(out, (uint32_t)out_size);
    free(out);
    return obj_value(res);
}

static inline bool bytes_is_space(uint8_t c)
{
    return (c == ' ' || c == '\t' || c == '\n' || c == '\r');
}

static TValue _bytes_split(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    BytesObject *sep = kl_arg_obj_as(0, bytes_type);
    int64_t maxsplit = kl_arg_int64(1);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    uint8_t *sep_data = sep->data + sep->offset;
    int64_t sep_size = sep->size;

    Object *list = kl_new_list();

    kl_gc_protect(&list);

    if (sep_size == 0) {
        Object *res = kl_bytes_from_data(base, (uint32_t)size);
        kl_list_append(list, obj_value(res));
        return obj_value(list);
    }

    int64_t start = 0;
    int64_t splits = 0;
    for (int64_t i = 0; i + sep_size <= size;) {
        if (maxsplit >= 0 && splits >= maxsplit) break;
        if (memcmp(base + i, sep_data, sep_size) == 0) {
            Object *res = kl_bytes_from_data(base + start, (uint32_t)(i - start));
            kl_list_append(list, obj_value(res));
            start = i + sep_size;
            splits++;
            i = start;
        } else {
            i++;
        }
    }

    Object *res = kl_bytes_from_data(base + start, (uint32_t)(size - start));
    kl_list_append(list, obj_value(res));
    return obj_value(list);
}

static TValue _bytes_rsplit(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 2);
    BytesObject *sep = kl_arg_obj_as(0, bytes_type);
    int64_t maxsplit = kl_arg_int64(1);

    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;
    uint8_t *sep_data = sep->data + sep->offset;
    int64_t sep_size = sep->size;

    Object *list = kl_new_list();

    kl_gc_protect(&list);

    if (sep_size == 0) {
        Object *res = kl_bytes_from_data(base, (uint32_t)size);
        kl_list_prepend(list, obj_value(res));
        return obj_value(list);
    }

    int64_t end = size;
    int64_t splits = 0;
    for (int64_t i = size - sep_size; i >= 0;) {
        if (maxsplit >= 0 && splits >= maxsplit) break;
        if (memcmp(base + i, sep_data, sep_size) == 0) {
            Object *res = kl_bytes_from_data(base + i + sep_size, (uint32_t)(end - (i + sep_size)));
            kl_list_prepend(list, obj_value(res));
            end = i;
            splits++;
            i = end - sep_size;
        } else {
            i--;
        }
    }

    Object *res = kl_bytes_from_data(base, (uint32_t)end);
    kl_list_prepend(list, obj_value(res));
    return obj_value(list);
}

static TValue _bytes_splitlines(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 0);
    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;

    Object *list = kl_new_list();

    kl_gc_protect(&list);

    int64_t line_start = 0;

    for (int64_t i = 0; i < size; i++) {
        uint8_t c = base[i];
        if (c == '\n') {
            Object *res = kl_bytes_from_data(base + line_start, (uint32_t)(i - line_start));
            kl_list_append(list, obj_value(res));
            line_start = i + 1;
        } else if (c == '\r') {
            Object *res = kl_bytes_from_data(base + line_start, (uint32_t)(i - line_start));
            kl_list_append(list, obj_value(res));
            if (i + 1 < size && base[i + 1] == '\n') {
                line_start = i + 2;
                i++;
            } else {
                line_start = i + 1;
            }
        }
    }

    if (line_start < size) {
        Object *res = kl_bytes_from_data(base + line_start, (uint32_t)(size - line_start));
        kl_list_append(list, obj_value(res));
    }
    return obj_value(list);
}

static TValue _bytes_strip(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 0);
    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;

    int64_t start = 0;
    while (start < size && bytes_is_space(base[start])) start++;
    int64_t end = size;
    while (end > start && bytes_is_space(base[end - 1])) end--;

    Object *res = kl_bytes_from_data(base + start, (uint32_t)(end - start));
    return obj_value(res);
}

static TValue _bytes_lstrip(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 0);
    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;

    int64_t start = 0;
    while (start < size && bytes_is_space(base[start])) start++;

    Object *res = kl_bytes_from_data(base + start, (uint32_t)(size - start));
    return obj_value(res);
}

static TValue _bytes_rstrip(TValue *self, TValue *args, int nargs)
{
    BytesObject *bytes = SELF_AS(bytes_type);

    ASSERT(nargs == 0);
    uint8_t *base = bytes->data + bytes->offset;
    int64_t size = bytes->size;

    int64_t end = size;
    while (end > 0 && bytes_is_space(base[end - 1])) end--;

    Object *res = kl_bytes_from_data(base, (uint32_t)end);
    return obj_value(res);
}

static MethodDef bytes_methods[] = {
    { "len", _bytes_len },
    { "fmt", _bytes_fmt },
    { "__init__", _bytes_init },
    { "__getitem__", _bytes_getitem },
    { "__setitem__", _bytes_setitem },
    { "__getslice__", _bytes_getslice },
    { "__setslice__", _bytes_setslice },
    { "__add__", _bytes_add },
    { "__mul__", _bytes_mul },
    { "join", _bytes_join },
    { "__contains__", _bytes_contains },
    { "__eq__", _bytes_eq },
    { "__ne__", _bytes_ne },
    { "__lt__", _bytes_lt },
    { "__le__", _bytes_le },
    { "__gt__", _bytes_gt },
    { "__ge__", _bytes_ge },
    { "hash", _bytes_hash },
    { "index", _bytes_index },
    { "rindex", _bytes_rindex },
    { "count", _bytes_count },
    { "copy", _bytes_copy },
    { "copy_str", _bytes_copy_str },
    { "fill", _bytes_fill },
    { "zero", _bytes_zero },
    { "view", _bytes_view },
    { "to_str", _bytes_tostr },
    { "to_hex", _bytes_to_hex },
    { "from_hex", _bytes_from_hex },
    { "from_bytes", _bytes_from_bytes },
    { "index_bytes", _bytes_index_bytes },
    { "rindex_bytes", _bytes_rindex_bytes },
    { "starts_with", _bytes_starts_with },
    { "ends_with", _bytes_ends_with },
    { "replace", _bytes_replace },
    { "split", _bytes_split },
    { "rsplit", _bytes_rsplit },
    { "splitlines", _bytes_splitlines },
    { "strip", _bytes_strip },
    { "lstrip", _bytes_lstrip },
    { "rstrip", _bytes_rstrip },
    { NULL, NULL },
};

/* `b""` is the only `bytes` of length zero, so every empty result is this one
 * object instead of a fresh allocation: a literal, a suffix, an empty join.
 * Nothing can be written through it because `bytes` is fixed-size, and being
 * static it is never freed. The data is a real object rather than NULL so that
 * a zero-length `memcpy` is never handed one. */
static uint8_t empty_bytes_data[1];

/* The shared empty bytes, a perm object made at startup (kl_init_empty_bytes).
 * Its data is a static "" (not a GC block): a perm object is never scanned,
 * so str_mark never sees it.
 */
static BytesObject *empty_bytes;

void kl_init_empty_bytes(void)
{
    empty_bytes = gc_alloc_perm_obj(empty_bytes, 0);
    INIT_OBJECT_HEAD(empty_bytes, &bytes_type, 0);
    empty_bytes->offset = 0;
    empty_bytes->size = 0;
    empty_bytes->data = empty_bytes_data;
}

static Object *get_empty_bytes(void)
{
    ASSERT(empty_bytes);
    return (Object *)empty_bytes;
}

static void bytes_mark(Object *self)
{
    BytesObject *bs = (BytesObject *)self;
    ASSERT(bs != empty_bytes);
    /* data may still be NULL while kl_new_bytes / kl_bytes_from_data build the
     * object (gc_alloc_bytes can collect); gc_mark ignores NULL
     */
    gc_mark(bs->data);
}

/* pub class bytes : Sequence[uint8] { ... } */
TypeObject bytes_type = {
    ._type = &type_type,
    .name = "bytes",
    .flags = TP_FLAGS_CLASS,
    .objsize = (sizeof(BytesObject)),
    .methdefs = (bytes_methods),
    ._mark = bytes_mark,
};

Object *kl_new_bytes(uint32_t size)
{
    if (size == 0) {
        return get_empty_bytes();
    }

    BytesObject *bytes = gc_alloc_obj(bytes);
    INIT_OBJECT_HEAD(bytes, &bytes_type, 0);
    kl_gc_protect(&bytes);
    bytes->offset = 0;
    bytes->size = size;
    bytes->data = gc_alloc_bytes(size);
    return (Object *)bytes;
}

Object *kl_bytes_from_data(uint8_t *data, uint32_t size)
{
    if (size == 0) {
        return get_empty_bytes();
    }

    BytesObject *bytes = gc_alloc_obj(bytes);
    INIT_OBJECT_HEAD(bytes, &bytes_type, 0);
    kl_gc_protect(&bytes);
    bytes->offset = 0;
    bytes->size = size;
    bytes->data = gc_alloc_bytes(size);
    memcpy(bytes->data, data, size);
    return (Object *)bytes;
}

Object *kl_bytes_from_data_perm(uint8_t *data, uint32_t size)
{
    if (size == 0) {
        return get_empty_bytes();
    }

    BytesObject *bytes = gc_alloc_perm_obj(bytes, 0);
    INIT_OBJECT_HEAD(bytes, &bytes_type, 0);
    bytes->offset = 0;
    bytes->size = size;
    bytes->data = gc_alloc_perm_bytes(size);
    memcpy(bytes->data, data, size);
    return (Object *)bytes;
}

#ifdef __cplusplus
}
#endif
