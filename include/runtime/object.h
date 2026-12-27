/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_OBJECT_H_
#define _KOALA_OBJECT_H_

#include "buffer.h"
#include "common.h"
#include "hashmap.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

/*---------------------------------------------------------------------------+
 |  Object & TValue                                                          |
 +---------------------------------------------------------------------------*/

#define OBJECT_HEAD \
    /* object's meta type object */ \
    struct _TypeObject *_type; \
    /* Size of the Koala-visible fields (dynamic size) */ \
    size_t _nfields;

typedef struct _Object {
    OBJECT_HEAD
} Object;

/* Assigns the type of a newly allocated object. */
#define INIT_OBJECT_HEAD(ob, type, nfields) \
    (ob)->_type = (type); \
    (ob)->_nfields = (nfields);

/** Retrieve the TypeObject of any Koala object. */
#define OB_TYPE(ob) (((Object *)(ob))->_type)

/** Check whether an object is of a specific type. */
#define IS_TYPE(ob, type) (OB_TYPE(ob) == type)

typedef struct _TValue {
    union {
        uintptr_t tag; // primitive tag OR reference marker
        void *itab;    // itable for traits
    };
    union {
        int64_t ival; // integer/bool payload
        double fval;  // floating‑point payload
        Object *obj;  // heap object pointer
    };
} TValue;

/*---------------------------------------------------------------------------+
 |   Tag Constants                                                           |
 +---------------------------------------------------------------------------*/

#define TAG_NIL      0
#define TAG_ERROR    1
#define TAG_BOOL     2
#define TAG_NO_VALUE 3

#define TAG_INT8  0b1000
#define TAG_INT16 0b1001
#define TAG_INT32 0b1010
#define TAG_INT64 0b1011

#define TAG_UINT8  0b1100
#define TAG_UINT16 0b1101
#define TAG_UINT32 0b1110
#define TAG_UINT64 0b1111

#define TAG_FLOAT16  0b010001
#define TAG_FLOAT32  0b010010
#define TAG_FLOAT64  0b010011
#define TAG_BFLOAT16 0b010100

// beyond this value, it's an object pointer
#define TAG_VAL_MAX 64
#define TAG_OBJECT  (TAG_VAL_MAX + 1)

/*---------------------------------------------------------------------------+
 |   Type Checking                                                           |
 +---------------------------------------------------------------------------*/

#define is_nil(x)      ((x)->tag == TAG_NIL)
#define is_error(x)    ((x)->tag == TAG_ERROR)
#define is_bool(x)     ((x)->tag == TAG_BOOL)
#define is_no_value(x) ((x)->tag == TAG_NO_VALUE)

/* Signed integers */
#define is_int8(x)  ((x)->tag == TAG_INT8)
#define is_int16(x) ((x)->tag == TAG_INT16)
#define is_int32(x) ((x)->tag == TAG_INT32)
#define is_int64(x) ((x)->tag == TAG_INT64)

/* Unsigned integers */
#define is_uint8(x)  ((x)->tag == TAG_UINT8)
#define is_uint16(x) ((x)->tag == TAG_UINT16)
#define is_uint32(x) ((x)->tag == TAG_UINT32)
#define is_uint64(x) ((x)->tag == TAG_UINT64)

/* Floating point */
#define is_float16(x)  ((x)->tag == TAG_FLOAT16)
#define is_float32(x)  ((x)->tag == TAG_FLOAT32)
#define is_float64(x)  ((x)->tag == TAG_FLOAT64)
#define is_bfloat16(x) ((x)->tag == TAG_BFLOAT16)

/* Category checks */
#define is_int_tag(tag)   (((tag) & ~(uintptr_t)0b11) == 0b1000)
#define is_uint_tag(tag)  (((tag) & ~(uintptr_t)0b11) == 0b1100)
#define is_float_tag(tag) (((tag) & 0b10000) == 0b10000)

#define is_int(x)   is_int_tag((x)->tag)
#define is_uint(x)  is_uint_tag((x)->tag)
#define is_float(x) (((x)->tag >= TAG_FLOAT16) && ((x)->tag <= TAG_BFLOAT16))

/* Primitive vs reference */
#define is_val(x) ((x)->tag < TAG_VAL_MAX)

// is_intf means it's an intf-table and value canbe any(primitive or object)
#define is_intf(x) ((x)->tag > TAG_OBJECT)

// is_ref means it's an object pointer
#define is_ref(x) ((x)->tag == TAG_OBJECT)

/*---------------------------------------------------------------------------+
 |   Value Construction                                                      |
 +---------------------------------------------------------------------------*/

/* clang-format off */
#define nil_value           (TValue){ .tag = TAG_NIL,    .ival = 0 }
#define error_value         (TValue){ .tag = TAG_ERROR,  .ival = -1 }
#define bool_value(x)       (TValue){ .tag = TAG_BOOL,   .ival = (int)(x) }
#define no_value            (TValue){ .tag = TAG_NO_VALUE, .ival = 0 }

/* Signed integers */
#define int8_value(x)       (TValue){ .tag = TAG_INT8,    .ival = (int8_t)(x) }
#define int16_value(x)      (TValue){ .tag = TAG_INT16,   .ival = (int16_t)(x) }
#define int32_value(x)      (TValue){ .tag = TAG_INT32,   .ival = (int32_t)(x) }
#define int64_value(x)      (TValue){ .tag = TAG_INT64,   .ival = (int64_t)(x) }

/* Unsigned integers */
#define uint8_value(x)      (TValue){ .tag = TAG_UINT8,   .ival = (uint8_t)(x) }
#define uint16_value(x)     (TValue){ .tag = TAG_UINT16,  .ival = (uint16_t)(x) }
#define uint32_value(x)     (TValue){ .tag = TAG_UINT32,  .ival = (uint32_t)(x) }
#define uint64_value(x)     (TValue){ .tag = TAG_UINT64,  .ival = (uint64_t)(x) }

/* Floating point (TEMP: stored as double; real impl should preserve bit pattern) */
#define float16_value(x)    (TValue){ .tag = TAG_FLOAT16,  .fval = (double)(x) }
#define float32_value(x)    (TValue){ .tag = TAG_FLOAT32,  .fval = (double)(x) }
#define float64_value(x)    (TValue){ .tag = TAG_FLOAT64,  .fval = (double)(x) }
#define bfloat16_value(x)   (TValue){ .tag = TAG_BFLOAT16, .fval = (double)(x) }

/* Reference value */
#define obj_value(x)         (TValue){ .tag = TAG_OBJECT, .obj = (Object *)(x) }
#define intf_value(_itab, x) (TValue){ .itab = (_itab), .obj = (Object *)(x) }

/*---------------------------------------------------------------------------+
 |   Value Extraction                                                        |
 +---------------------------------------------------------------------------*/

#define to_bool(v)     ({ ASSERT(is_bool(v)); (v)->ival; })

/* Signed integers */
#define to_int8(v)     ({ ASSERT(is_int8(v)); (int8_t)(v)->ival; })
#define to_int16(v)    ({ ASSERT(is_int16(v)); (int16_t)(v)->ival; })
#define to_int32(v)    ({ ASSERT(is_int32(v)); (int32_t)(v)->ival; })

/*
An int64 value: a widened value keeps its own tag at run time, so any signed integer, or an
unsigned one narrower than 64 bits, arrives here; all of them fit an int64.
*/
#define is_widened_int64(x) \
    (is_int(x) || (x)->tag == TAG_UINT8 || (x)->tag == TAG_UINT16 || (x)->tag == TAG_UINT32)

#define to_int64(v)    ({ ASSERT(is_widened_int64(v)); (int64_t)(v)->ival; })
#define to_int(v)      ({ ASSERT(is_widened_int64(v)); (int64_t)(v)->ival; })

/* Unsigned integers */
#define to_uint8(v)    ({ ASSERT(is_uint8(v)); (uint8_t)(v)->ival; })
#define to_uint16(v)   ({ ASSERT(is_uint16(v)); (uint16_t)(v)->ival; })
#define to_uint32(v)   ({ ASSERT(is_uint32(v)); (uint32_t)(v)->ival; })
#define to_uint64(v)   ({ ASSERT(is_uint64(v)); (uint64_t)(v)->ival; })
#define to_uint(v)     ({ ASSERT(is_uint(v)); (uint64_t)(v)->ival; })

/* Floating point (TEMP: stored as double; real impl should preserve bit pattern) */
#define to_float16(v)  ({ ASSERT(is_float16(v)); (_Float16)(v)->fval; })
#define to_float32(v)  ({ ASSERT(is_float32(v)); (float)(v)->fval; })
#define to_float64(v)  ({ ASSERT(is_float64(v)); (v)->fval; })
#define to_bfloat16(v) ({ ASSERT(is_bfloat16(v)); (__bf16)(v)->fval; })

#define to_float(v)    ({ ASSERT(is_float(v)); (double)(v)->fval; })

/* clang-format on */

/*---------------------------------------------------------------------------+
 |  Koala Instance Object Layout                                             |
 +---------------------------------------------------------------------------*/

typedef struct _InstObject {
    OBJECT_HEAD
    TValue fields[0];
} InstObject;

Object *kl_new_instance(struct _TypeObject *tp);
#define NR_FIELDS(obj) ((obj)->_nfields)

/*---------------------------------------------------------------------------+
 |  Type Object                                                              |
 +---------------------------------------------------------------------------*/

typedef TValue (*NativeFunc)(TValue *self, TValue *args, int nargs);

typedef struct _MethodDef {
    /* The name of func/method */
    char *name;
    /* The C function */
    NativeFunc cfunc;
} MethodDef;

typedef Object *(*AllocFunc)(struct _TypeObject *tp);
typedef void (*FreeFunc)(Object *self);
typedef void (*MarkFunc)(Object *self);
typedef TValue (*CallFunc)(TValue *self, TValue *args, int nargs);

#define TP_FLAGS_VALUE (1 << 0)
#define TP_FLAGS_CLASS (1 << 1)
#define TP_FLAGS_READY (1 << 2)
/* gc-allocated type: internals released by type_type._free; static types are cleaned by
 * kl_fini_types */
#define TP_FLAGS_HEAP (1 << 3)
/* class declared with type parameters (a generic class); its open template and
 * every monomorphized instance share this one TypeObject */
#define TP_FLAGS_GENERIC (1 << 4)
/* every declared field is a scalar: instances hold no reference, so the
 * collector can blacken them without scanning or queueing them */
#define TP_FLAGS_NOSCAN (1 << 5)

/**
 * Object memory layout:
 * +-----------------------------------+
 * | TypeObject *type                  |  <- Object Header (sizeof(BaseObject))
 * +-----------------------------------+
 * | size_t _size                       |  <- Size of the Koala-visible fields (dynamic size)
 * +-----------------------------------+
 * | TValue fields[num_fields]         |  <- Koala-visible fields (dynamic size)
 * +-----------------------------------+
 * | char priv_data[priv_size]         |  <- C-private opaque payload (dynamic size)
 * +-----------------------------------+
 *
 * NOTE: The 'priv_data' region is entirely invisible to Koala bytecode.
 *       It is managed exclusively by the C native runtime side.
 */

typedef struct _TypeObject {
    OBJECT_HEAD

    /* Interface tables */
    Vector itables;
    /* slots */
    Object **slots;

    /* Type name */
    char *name;
    /* size of the object */
    uint32_t objsize;
    /* TP_FLAGS_XXX */
    uint16_t flags;
    /* tag value for TP_FLAGS_VALUE */
    uint16_t tag;
    /* alloc function */
    AllocFunc _alloc;
    /* finalizer: releases native resources (fds, child processes) held by
       the object; it does not free the object memory itself */
    FreeFunc _free;
    /* gc mark function */
    MarkFunc _mark;

    /* fields */
    Vector fields;
    /* methods */
    Vector methods;
    /* fields and methods */
    HashMap members;
    /* module */
    Object *module;
    /* methoddefs */
    MethodDef *methdefs;
} TypeObject;

typedef struct _IntfTable {
    char *name;
    int num_funcs;
    int num_parents;
    Object **methods;
    struct _IntfTable **parents;
    TypeObject *tp;
} IntfTable;

#define tp_is_ref_type(tp) (!((tp)->flags & TP_FLAGS_VALUE))

// extract obj from an intf value; only valid when impl is a reference type
#define intf_to_obj(v) \
    ({ \
        ASSERT(is_intf(v)); \
        IntfTable *_itab = (IntfTable *)(v)->itab; \
        ASSERT(_itab && tp_is_ref_type(_itab->tp)); \
        (v)->obj; \
    })

static inline Object *to_obj(TValue *v)
{
    if (is_ref(v)) return v->obj;
    return intf_to_obj(v);
}

/*---------------------------------------------------------------------------+
 |  Field Object                                                             |
 +---------------------------------------------------------------------------*/

typedef struct _FieldObject {
    OBJECT_HEAD
    char *name;
    Object *owner;
    int type;
    int index; // index in the instance's fields[]
} FieldObject;

extern TypeObject field_type;
Object *kl_new_field(char *name, int type, int index, Object *owner);

extern TypeObject global_type;
#define IS_GLOBAL(ob) IS_TYPE((ob), &global_type)
Object *kl_new_global(char *name, int index, Object *m);

typedef struct _GlobalObject {
    OBJECT_HEAD
    char *name;
    Object *module;
    int index;
} GlobalObject;

/*---------------------------------------------------------------------------+
 |  CFunc&Code Object                                                        |
 +---------------------------------------------------------------------------*/

typedef struct _CFuncObject {
    OBJECT_HEAD
    Object *owner;
    NativeFunc func;
    int not_impl;
    int is_static; /* static method: caller passes no 'self' */
    char *name;
    void *priv;
} CFuncObject;

struct _JitEntry;

/* A named local of a function for the debugger (debug profile only, -g):
 * the name -> slot mapping is stable because simple RA never reuses registers
 */
typedef struct _LocalName {
    char *name;    // source name (atom)
    uint32_t slot; // register slot in cf->locals
} LocalName;

typedef struct _CodeObject {
    OBJECT_HEAD
    Object *owner;
    int flags;
#define CODE_FLAG_PUB  (1 << 0)
#define CODE_FLAG_METH (1 << 1)

    /* all locals, include parameters */
    int nlocals;
    /* start_pc of this code */
    int start_pc;
    /* number of insns */
    int num_insns;
    /* max call arguments */
    int max_call_args;
    /* number of declared parameters, excluding a method's implicit self */
    int nargs;
    /* name */
    char *name;

    /* baseline JIT (v1): cached native code + hotness bookkeeping */
    struct _JitEntry *jit;
    uint32_t jit_hotness;
    uint8_t jit_tried;

    /* named locals for the debugger (LocalName entries), empty in the normal profile */
    Vector local_names;
} CodeObject;

extern TypeObject cfunc_type;
extern TypeObject code_type;

#define IS_CFUNC(ob) IS_TYPE((ob), &cfunc_type)
#define IS_CODE(ob)  IS_TYPE((ob), &code_type)

Object *kl_new_code(char *name, Object *owner);
Object *kl_new_cfunc(char *name, NativeFunc fn, Object *owner);

/*---------------------------------------------------------------------------+
 |  String related                                                           |
 +---------------------------------------------------------------------------*/

/*
 * A str: valid UTF-8 text, any invalid byte replaced by U+FFFD when it was made. Its length,
 * indexes and slices count characters (code points). The text is the bytes [start, end) of
 * `data`. An owner str has a GC bytes block of size + 1 bytes with data[size] == '\0'
 * (a permanent invariant); a step-1 slice is a view sharing the owner's block, so its text
 * is not necessarily 0-terminated -- use kl_str_cstr() when a C string is needed.
 */
typedef struct _StringObject {
    OBJECT_HEAD
    char *data;
    size_t size;
    size_t start;
    size_t end;
    /* characters (code points) */
    size_t nchars;
    /* every character is ASCII: a character index is a byte offset */
    int ascii;
    /* cached hash code, 0 = not computed yet; a str is immutable so it never changes */
    uint32_t hashcode;
    /* For a non-ASCII str, built when first needed: the byte offset of every 64th character, and
       the last character index looked up with its byte offset, so that a scan by index is O(1)
       per step. */
    uint32_t *offsets;
    size_t cached_char;
    size_t cached_byte;
    /*
     * lazily materialized NUL-terminated copy of a view's text (kl_str_cstr_slow),
     * NULL until first needed; malloc'd like offsets and released by str_free
     */
    char *cstr;
} StringObject;

#define IS_STR(ob) IS_TYPE((ob), &str_type)

#define STR_BUF(ob)    (((StringObject *)(ob))->data + ((StringObject *)(ob))->start)
#define STR_LEN(ob)    (((StringObject *)(ob))->end - ((StringObject *)(ob))->start)
#define STR_NCHARS(ob) (((StringObject *)(ob))->nchars)

/*
 * Materialize a view's text as a NUL-terminated C string, cached on the str
 * (see kl_str_cstr). Called only when the buffer does not already end with
 * '\0'; the copy is malloc'd and released by str_free when the GC frees the
 * str, so the caller never frees it.
 */
char *kl_str_cstr_slow(Object *o);

/*
 * The str as a NUL-terminated C string for libc/POSIX APIs. An owner str
 * already ends with '\0' (its buffer has one extra byte), and so does a view
 * whose end falls on the owner's '\0': both return the buffer with no copy.
 * Any other view materializes a copy once, cached on the str. The result
 * stays valid as long as the str object is alive; no free is needed.
 */
static inline char *kl_str_cstr(Object *o)
{
    char *buf = STR_BUF(o);
    if (buf[STR_LEN(o)] == '\0') return buf;
    return kl_str_cstr_slow(o);
}

Object *kl_new_nstr(char *s, size_t len);

/* make the shared empty str, at startup before any thread runs */
void kl_init_empty_str(void);
/* a str of the constant pool, never freed */
Object *kl_new_perm_nstr(char *s, size_t len);
static inline Object *kl_new_str(char *s) { return kl_new_nstr(s, strlen(s)); }

/* The byte offset of character `ci` of the str `s`, clamped to 0..nchars (nchars gives the end). */
size_t kl_str_byte_offset(Object *s, int64_t ci);

/* The character index of byte offset `offset` of the str `s`, which starts a character. */
int64_t kl_str_char_index(Object *s, size_t offset);
Object *kl_new_fmt_str(char *fmt, ...);

/*---------------------------------------------------------------------------+
 |  Slice related                                                            |
 +---------------------------------------------------------------------------*/

typedef struct _SliceObject {
    OBJECT_HEAD
    TValue start;
    TValue end;
    TValue step;
} SliceObject;

extern TypeObject slice_type;
#define IS_SLICE(ob) IS_TYPE((ob), &slice_type)

Object *kl_new_slice(TValue *items);
Object *kl_new_perm_slice(TValue *items);

int slice_adjust(int64_t *_start, int64_t *_end, int64_t step, int64_t len);
int64_t slice_count(int64_t start, int64_t end, int64_t step);

/*---------------------------------------------------------------------------+
 |  APIs of Object, TValue, TypeObject & ModuleObject                        |
 +---------------------------------------------------------------------------*/

void stbl_init(HashMap *map);
void stbl_fini(HashMap *map);
void stbl_add_obj(HashMap *map, char *name, Object *obj);
Object *stbl_find_obj(HashMap *map, char *name);
/* visit every object of the table; the visitor returns non-zero to stop early */
void stbl_foreach_obj(HashMap *map, int (*visit)(Object *, void *), void *ud);

extern TypeObject type_type;
extern TypeObject nil_type;
extern TypeObject bool_type;
extern TypeObject str_type;
extern TypeObject exc_type;
// extern TypeObject field_type;
// shared by all int/uint types
extern TypeObject int8_type;
extern TypeObject int16_type;
extern TypeObject int32_type;
extern TypeObject int64_type;

extern TypeObject uint8_type;
extern TypeObject uint16_type;
extern TypeObject uint32_type;
extern TypeObject uint64_type;

// shared by all float types
extern TypeObject float16_type;
extern TypeObject float32_type;
extern TypeObject float64_type;
extern TypeObject bfloat16_type;

extern TypeObject fmt_type;

/* tag -> primitive type map, single exported copy defined in typeobj.c */
extern TypeObject *kl_tag_types[];
#define KL_TAG_TYPES_LEN (TAG_BFLOAT16 + 1)

static inline TypeObject *kl_typeof(TValue *val)
{
    if (is_intf(val)) {
        IntfTable *itab = val->itab;
        return itab->tp;
    }

    if (is_ref(val)) {
        Object *obj = to_obj(val);
        return OB_TYPE(obj);
    }

    ASSERT(val->tag < KL_TAG_TYPES_LEN);
    return kl_tag_types[val->tag];
}

void kl_init_type(TypeObject *tp);
void kl_fini_static_types(void);
TypeObject *kl_new_type(char *name, int flags);
int kl_tp_add_field(TypeObject *tp, char *name, Object *field);
int kl_tp_add_method(TypeObject *tp, char *name, int slotid, Object *meth);

Object *kl_type_find(TypeObject *tp, char *name);

/* Find the itable implementing trait `name` (bare trait name, `len` bytes, not
 * necessarily 0-terminated) in tp->itables, inherited traits included. NULL when
 * the type does not implement it. Used by OP_DYNAMIC_CAST (VM and JIT). */
IntfTable *kl_tp_find_itab(TypeObject *tp, char *name, size_t len);

typedef struct _Formatter {
    OBJECT_HEAD
    Buffer buf;
} Formatter;

#define IS_FMT(ob) IS_TYPE((ob), &fmt_type)

Formatter *kl_new_formatter(size_t size);
void kl_free_formatter(Formatter *fmt);
void kl_fmt_write_str(Formatter *fmt, char *s, size_t len);
Object *kl_fmt_result(Formatter *fmt);
void kl_fmt_clear(Formatter *fmt);

/*---------------------------------------------------------------------------+
 |    Get raw value from TValue helpers                                      |
 +---------------------------------------------------------------------------*/

static inline int to_raw_bool(TValue *v)
{
    if (is_bool(v)) return (int)v->ival;

    ASSERT(is_intf(v));
    IntfTable *itab = (IntfTable *)(v)->itab;
    ASSERT(itab);
    TypeObject *tp = itab->tp;
    ASSERT(tp == &bool_type);

    return (int)v->ival;
}

static inline double to_raw_float(TValue *v)
{
    if (is_float(v)) return v->fval;

    ASSERT(is_intf(v));
    IntfTable *itab = (IntfTable *)(v)->itab;
    ASSERT(itab);
    TypeObject *tp = itab->tp;
    ASSERT(is_float_tag(tp->tag));
    return v->fval;
}

static inline int64_t to_raw_int(TValue *v)
{
    if (is_int(v)) return v->ival;

    ASSERT(is_intf(v));
    IntfTable *itab = (IntfTable *)(v)->itab;
    ASSERT(itab);
    TypeObject *tp = itab->tp;
    ASSERT(is_int_tag(tp->tag));

    return v->ival;
}

static inline uint64_t to_raw_uint(TValue *v)
{
    if (is_uint(v)) return (uint64_t)v->ival;

    ASSERT(is_intf(v));
    IntfTable *itab = (IntfTable *)(v)->itab;
    ASSERT(itab);
    TypeObject *tp = itab->tp;
    ASSERT(is_uint_tag(tp->tag));

    return (uint64_t)v->ival;
}

/*
 * An int, uint or bool value, in either form: a plain primitive, or an intf value wrapping one
 * (a primitive returned by an erased generic call comes back that way, e.g. 'min(int8, int8)'
 * has no int8 specialization). The payload of both forms sits in the same slot, so the VM int
 * ops read 'ival' directly and only check the shape of the operand with this predicate.
 */
static inline int is_int_uint(TValue *v)
{
    if (is_int(v) || is_uint(v) || is_bool(v)) return 1;

    if (!is_intf(v)) return 0;

    IntfTable *itab = (IntfTable *)(v)->itab;
    if (!itab) return 0;

    uint16_t tag = itab->tp->tag;
    return is_int_tag(tag) || is_uint_tag(tag) || itab->tp == &bool_type;
}

/*
 * A float value, in either form: a plain primitive, or an intf value wrapping one (a primitive
 * returned by an erased generic call comes back that way, e.g. 'max(float16, float16)' has no
 * float16 specialization). The payload of both forms sits in the same slot, so the VM float ops
 * read 'fval' directly and only check the shape of the operand with this predicate.
 */
static inline int is_float_value(TValue *v)
{
    if (is_float(v)) return 1;

    if (!is_intf(v)) return 0;

    IntfTable *itab = (IntfTable *)(v)->itab;
    if (!itab) return 0;

    return is_float_tag(itab->tp->tag);
}

// Interface object structure that holds a reference to the interface table and the actual object.
typedef struct _IntfObject {
    IntfTable *itab;
    Object *obj;
} IntfObject;

#define to_intf(v) \
    (IntfObject) { .itab = (v)->itab, .obj = (v)->obj }

/*---------------------------------------------------------------------------+
 |   Argument Helpers — extract typed arguments from args[]                  |
 +---------------------------------------------------------------------------*/

#define kl_arg_obj(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_obj(args + index); \
    })

#define kl_arg_obj_as(index, tp_type) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_TYPE(o, &tp_type)); \
        (void *)o; \
    })

#define kl_arg_intf(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_intf(args + index); \
    })

#define kl_arg_uint8(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_uint8(args + index); \
    })

#define kl_arg_int64(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_int64(args + index); \
    })

#define kl_arg_int(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_int(args + index); \
    })

#define kl_arg_uint(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_uint(args + index); \
    })

#define kl_arg_float64(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_float64(args + index); \
    })

#define kl_arg_float(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_float(args + index); \
    })

#define kl_arg_bool(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        to_bool(args + index); \
    })

/*
 * The str argument as a NUL-terminated C string, safe for libc/POSIX APIs.
 * A view materializes a cached copy on first use (see kl_str_cstr); the
 * result needs no free and stays valid while the argument str is alive.
 * For raw bytes with a length, use kl_arg_strobj with STR_BUF/STR_LEN.
 */
#define kl_arg_str(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_STR(o)); \
        kl_str_cstr(o); \
    })

#define kl_arg_strobj(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_STR(o)); \
        (void *)o; \
    })

#define kl_arg_slice(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_SLICE(o)); \
        (void *)o; \
    })

#define kl_arg_tuple(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_TUPLE(o)); \
        (void *)o; \
    })

#define kl_arg_range(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_RANGE(o)); \
        (void *)o; \
    })

#define kl_arg_fmt(index) \
    ({ \
        ASSERT(index >= 0 && index < nargs); \
        Object *o = to_obj(args + index); \
        ASSERT(IS_FMT(o)); \
        (void *)o; \
    })

static inline TValue kl_val_str(char *s)
{
    Object *so = kl_new_str(s);
    return obj_value(so);
}

static inline TValue kl_val_nstr(char *s, size_t len)
{
    Object *so = kl_new_nstr(s, len);
    return obj_value(so);
}

// string from buffer and free the buffer
#define kl_val_str_from_buf(buf) \
    ({ \
        TValue v = kl_val_nstr(BUF_STR(buf), BUF_LEN(buf)); \
        FINI_BUF(buf); \
        v; \
    })

#define SELF_AS(tp_type) \
    ({ \
        Object *o = to_obj(self); \
        ASSERT(IS_TYPE(o, &tp_type)); \
        (void *)o; \
    })

/*---------------------------------------------------------------------------+
 |  Native Library API                                                       |
 +---------------------------------------------------------------------------*/

Object *kl_get_native(Object *m, char *name);

typedef struct _NativeLib {
    char *name;
    void *handle;
    HashMap symbols;
} NativeLib;

int kl_reg_func(NativeLib *lib, char *name, NativeFunc fn);
int kl_reg_meth(NativeLib *lib, char *cls, char *meth, NativeFunc fn);
int kl_reg_type(NativeLib *lib, TypeObject *tp);

TValue kl_call_code(Object *code, TValue *args, int nargs);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_OBJECT_H_ */
