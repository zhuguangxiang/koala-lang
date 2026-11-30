/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_TYPESPEC_H_
#define _KOALA_TYPESPEC_H_

#include "buffer.h"
#include "hashmap.h"
#include "loc.h"
#include "log.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum _TypeKind {
    TYPE_NO_TYPE,
    TYPE_INT,
    TYPE_ENUM, // sealed int64, sym_id is the enum symbol
    TYPE_FLOAT,
    TYPE_BFLOAT16,
    TYPE_BOOL,
    TYPE_STR,
    TYPE_ANY,
    TYPE_VA_LIST,
    TYPE_TYPE,
    TYPE_UNION,
    TYPE_UNRESOLVED,
    TYPE_GENERIC_VAR,
    TYPE_GENERIC_REF,
    TYPE_KLASS,
    TYPE_PROTO,
    TYPE_OPTIONAL,
    TYPE_PACKAGE,
    TYPE_MANGLED, // only for loading from klc
} TypeKind;

typedef struct _TypeIdent {
    char *name;
    Loc loc;
} TypeIdent;

#define MOD_ID(_name, _s, _l)  TypeIdent _name = { _s, _l }
#define NAME_ID(_name, _s, _l) TypeIdent _name = { _s, _l }

typedef struct _TypeSpec {
    HashMapEntry hnode;
    TypeKind kind;
    int checked;
    int sym_id;
    int type_id;
    char *signature;
    Loc loc;
    union {
        // int/float width
        struct {
            int width;
            int sign;
        } int_flt_info;

        // T
        struct {
            char *pkg;
            char *owner;
            char *name;
            int index;
        } generic_var;

        // Open: args include T
        // List[T], not include List[int]
        struct {
            char *pkg;
            char *name;
            Vector *args;
        } generic_ref;

        // T, Bar, Bar[T], Bar[int], only used during parsing stage.
        struct {
            TypeIdent pkg;
            TypeIdent name;
            Vector *args;
        } unresolved;

        // A | B | C
        struct {
            Vector *args;
        } union_type;

        // Closed: klass type for definition
        // don't have any T args, all args are concrete types
        // don't save parameter types here
        // include List[int], not include List[T]
        struct {
            char *pkg;
            char *name;
        } klass_type;

        struct {
            char *pkg;
            char *name;
        } enum_type;

        // proto type
        struct {
            Vector *args;
            struct _TypeSpec *ret;
        } proto_type;

        // optional
        struct {
            struct _TypeSpec *src;
        } opt;

        // va-list
        struct {
            struct _TypeSpec *src;
        } va_list;

        // tuple
        struct {
            Vector *args;
        } tuple;

        char *pkg_path; // package path for package type

        // mangled type, not interned, only used during loading from klc
        // _Z4Listi -> List[int] (string -> struct)
        struct {
            char *path;
            char *name;
            Vector *args;
        } mangled;
    };
} TypeSpec;

#define type_spec_loc(ty, _loc) (ty)->loc = (_loc)

TypeSpec *generic_var_type_spec(char *name, int index, int sym_id, char *owner);
TypeSpec *generic_ref_type_spec(char *full_pkg, char *name, Vector *args, int sym_id);
TypeSpec *unresolved_type_spec(TypeIdent *pkg, TypeIdent name, Vector *args);
TypeSpec *union_type_spec(TypeSpec *first, TypeSpec *second);
void union_type_spec_add(TypeSpec *ts, TypeSpec *arg);
TypeSpec *union_type_spec_intern(Vector *args);
TypeSpec *klass_type_spec(char *path, char *name);
TypeSpec *func_type_spec(Vector *args, TypeSpec *ret);
TypeSpec *func_type_spec_intern(Vector *args, TypeSpec *ret);
TypeSpec *func_type_spec_from_arginfo(Vector *arg_infos, TypeSpec *ret);
TypeSpec *optional_type_spec(TypeSpec *src);
TypeSpec *optional_type_spec_intern(TypeSpec *src);
Vector *type_spec_vec_copy(Vector *args);
TypeSpec *va_list_type_spec(TypeSpec *src);
TypeSpec *va_list_type_spec_intern(TypeSpec *src);
TypeSpec *pkg_type_spec(char *path);
/* enum is a sealed int64 type, its sym_id refers to the enum symbol */
TypeSpec *enum_type_spec(char *path, char *name);
static inline int type_is_enum(TypeSpec *ts) { return ts && ts->kind == TYPE_ENUM; }

#define bytes_type_spec() klass_type_spec("std/builtin", "bytes")

static inline int type_is_no_type(TypeSpec *ts) { return ts->kind == TYPE_NO_TYPE; }
static inline int type_is_optional(TypeSpec *ts) { return ts->kind == TYPE_OPTIONAL; }
static inline int type_is_bool(TypeSpec *ts) { return ts->kind == TYPE_BOOL; }
static inline int type_is_valist(TypeSpec *ts) { return ts->kind == TYPE_VA_LIST; }

static inline int type_is_int(TypeSpec *ts)
{
    return (ts->kind == TYPE_INT && ts->int_flt_info.sign == 1);
}

static inline int type_is_int64(TypeSpec *ts)
{
    return (ts->kind == TYPE_INT && ts->int_flt_info.sign == 1 && ts->int_flt_info.width == 8);
}

static inline int type_is_uint64(TypeSpec *ts)
{
    return (ts->kind == TYPE_INT && ts->int_flt_info.sign == 0 && ts->int_flt_info.width == 8);
}

static inline int type_is_uint(TypeSpec *ts)
{
    return (ts->kind == TYPE_INT && ts->int_flt_info.sign == 0);
}

static inline int int_type_width(TypeSpec *ts) { return ts->int_flt_info.width; }
static inline int float_type_width(TypeSpec *ts) { return ts->int_flt_info.width; }

static inline int type_is_any(TypeSpec *ts) { return ts->kind == TYPE_ANY; }
int type_is_any_or_opt_any(TypeSpec *ts);

static inline int type_is_str(TypeSpec *ts) { return ts->kind == TYPE_STR; }
static inline int type_is_float(TypeSpec *ts) { return ts->kind == TYPE_FLOAT; }
static inline int type_is_bfloat16(TypeSpec *ts) { return ts->kind == TYPE_BFLOAT16; }
/* any floating type, IEEE (f16/f32/f64) or bfloat16 */
static inline int type_is_any_float(TypeSpec *ts)
{
    return ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16;
}
static inline int type_is_type(TypeSpec *ts) { return ts->kind == TYPE_TYPE; }
static inline int type_is_union(TypeSpec *ts) { return ts->kind == TYPE_UNION; }
int type_is_union_member(TypeSpec *union_ts, TypeSpec *mbr_ts);
static inline int type_is_generic_var(TypeSpec *ts) { return ts->kind == TYPE_GENERIC_VAR; }
static inline int type_is_generic_ref(TypeSpec *ts) { return ts->kind == TYPE_GENERIC_REF; }
static inline int type_is_klass(TypeSpec *ts) { return ts->kind == TYPE_KLASS; }
static inline int type_is_proto(TypeSpec *ts) { return ts->kind == TYPE_PROTO; }
int type_is_some_klass(TypeSpec *ts, char *name);
static inline int type_is_tuple(TypeSpec *ts) { return type_is_some_klass(ts, "tuple"); }
static inline int type_is_range(TypeSpec *ts) { return type_is_some_klass(ts, "range"); }
static inline int type_is_list(TypeSpec *ts) { return type_is_some_klass(ts, "list"); }
static inline int type_is_slice(TypeSpec *ts) { return type_is_some_klass(ts, "slice"); }
static inline int type_is_bytes(TypeSpec *ts) { return type_is_some_klass(ts, "bytes"); }

int match_type_spec(TypeSpec *ts, char *name, TypeSpec **it_ts, TypeSpec **arg_ts);

#define match_sequence(ts, it_ts, arg_ts) match_type_spec(ts, "Sequence", it_ts, arg_ts)

#define match_iter(ts, it_ts, arg_ts) \
    (match_type_spec(ts, "Iterator", it_ts, arg_ts) || \
     match_type_spec(ts, "Iterable", it_ts, arg_ts))

#define type_is_iter(ts)     match_iter(ts, NULL, NULL)
#define type_is_iterator(ts) match_type_spec(ts, "Iterator", NULL, NULL)
#define type_is_iterable(ts) match_type_spec(ts, "Iterable", NULL, NULL)

#define type_is_seq(ts) match_sequence(ts, NULL, NULL)
#define type_is_map(ts) match_type_spec(ts, "Map", NULL, NULL)

int type_spec_to_str(TypeSpec *ts, Buffer *buf);
TypeSpec *type_spec_from_str(const char *s);

void type_spec_print(TypeSpec *ts, Buffer *buf);
void type_spec_str_print(char *s, Buffer *buf);
void type_spec_name_print(const char *name, Buffer *buf);
char *type_spec_friendly_name(const char *name);
char *type_spec_friendly_signature(const char *sig);

void typespec_init(void);
void typespec_fini(void);
TypeSpec *type_spec_intern(TypeSpec *ts);
TypeSpec *type_spec_get_by_id(int type_id);

static inline TypeSpec *no_type_spec(void) { return type_spec_get_by_id(0); }
static inline TypeSpec *int8_type_spec(void) { return type_spec_get_by_id(1); }
static inline TypeSpec *uint8_type_spec(void) { return type_spec_get_by_id(2); }
static inline TypeSpec *int16_type_spec(void) { return type_spec_get_by_id(3); }
static inline TypeSpec *uint16_type_spec(void) { return type_spec_get_by_id(4); }
static inline TypeSpec *int32_type_spec(void) { return type_spec_get_by_id(5); }
static inline TypeSpec *uint32_type_spec(void) { return type_spec_get_by_id(6); }
static inline TypeSpec *int64_type_spec(void) { return type_spec_get_by_id(7); }
static inline TypeSpec *uint64_type_spec(void) { return type_spec_get_by_id(8); }
static inline TypeSpec *bool_type_spec(void) { return type_spec_get_by_id(9); }
static inline TypeSpec *str_type_spec(void) { return type_spec_get_by_id(10); }
static inline TypeSpec *any_type_spec(void) { return type_spec_get_by_id(11); }
static inline TypeSpec *float16_type_spec(void) { return type_spec_get_by_id(12); }
static inline TypeSpec *float32_type_spec(void) { return type_spec_get_by_id(13); }
static inline TypeSpec *float64_type_spec(void) { return type_spec_get_by_id(14); }
static inline TypeSpec *bfloat16_type_spec(void) { return type_spec_get_by_id(15); }
static inline TypeSpec *type_type_spec(void) { return type_spec_get_by_id(16); }

void install_builtin_types(HashMap *stbl);
void type_spec_free(TypeSpec *ts);
char *mangle_type_name(char *base_name, Vector *tp_args);
char *mangle_func_name(char *base_name, Vector *tp_args);
char *mangle_class_name(char *base_name, Vector *tp_args);

bool type_spec_equal_exact(TypeSpec *a, TypeSpec *b);

int ts_symbol_is_klass(TypeSpec *ts);
int ts_symbol_is_trait(TypeSpec *ts);

#ifndef NOLOG
/* clang-format off */
#define log_type_spec(ts) do {        \
    BUF(buf);                           \
    type_spec_print(ts, &buf);          \
    log_info("  '%s'", BUF_STR(buf));   \
    FINI_BUF(buf);                      \
} while (0)
/* clang-format on */
#else
#define log_type_spec(ts) ((void *)(ts))
#endif

/* clang-format off */
#define print_type_spec(ts) do {    \
    BUF(buf);                       \
    type_spec_print(ts, &buf);      \
    printf(" %s", BUF_STR(buf));    \
    FINI_BUF(buf);                  \
} while (0)
/* clang-format on */

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_TYPESPEC_H_ */
