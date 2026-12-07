/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "atom.h"
#include "log.h"
#include "symbol.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

static HashMap type_map;
static Vector type_list;

static int type_spec_equal(TypeSpec *ts1, TypeSpec *ts2)
{
    if (ts1 == ts2) return 1;
    if (!ts1 || !ts2) return 0;
    if (ts1->kind != ts2->kind) return 0;
    int eq = (ts1->signature == ts2->signature);
    if (eq) return 1;
    eq = !strcmp(ts1->signature, ts2->signature);
    return eq;
}

static uint64_t type_spec_hash(TypeSpec *ts) { return str_hash(ts->signature); }

static void type_spec_vec_free(Vector *vec)
{
    if (!vec) return;
    TypeSpec *ts;
    vector_foreach(ts, vec) {
        if (!ts) continue;
        type_spec_free(ts);
    }
    vector_destroy(vec);
}

void type_spec_free(TypeSpec *ts)
{
    if (!ts) return;

    if (ts->type_id >= 0) {
        // interned type spec, do not free
        return;
    }

    // free args
    if (ts->kind == TYPE_GENERIC_REF) {
        Vector *args = ts->generic_ref.args;
        type_spec_vec_free(args);
        ts->generic_ref.args = NULL;
    } else if (ts->kind == TYPE_UNRESOLVED) {
        Vector *args = ts->unresolved.args;
        type_spec_vec_free(args);
        ts->unresolved.args = NULL;
    } else if (ts->kind == TYPE_PROTO) {
        Vector *args = ts->proto_type.args;
        type_spec_vec_free(args);
        ts->proto_type.args = NULL;
    } else if (ts->kind == TYPE_UNION) {
        Vector *args = ts->union_type.args;
        type_spec_vec_free(args);
        ts->union_type.args = NULL;
    } else if (ts->kind == TYPE_MANGLED) {
        Vector *args = ts->mangled.args;
        type_spec_vec_free(args);
        ts->mangled.args = NULL;
    }

    mm_free(ts);
}

TypeSpec *type_spec_get_by_id(int type_id) { return vector_get(&type_list, type_id); }

static TypeSpec *_no_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_NO_TYPE;
    ts->signature = atom_str("");
    ts->sym_id = -1;
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_int_type_spec(int width, int sign)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_INT;
    ts->int_flt_info.width = width;
    ts->int_flt_info.sign = sign;
    ts->sym_id = -1;
    if (width == 1) {
        ts->signature = sign ? atom_str("c") : atom_str("C");
    } else if (width == 2) {
        ts->signature = sign ? atom_str("s") : atom_str("S");
    } else if (width == 4) {
        ts->signature = sign ? atom_str("i") : atom_str("I");
    } else {
        ts->signature = sign ? atom_str("j") : atom_str("J");
    }
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_float_type_spec(int width)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_FLOAT;
    ts->int_flt_info.sign = 1;
    ts->int_flt_info.width = width;
    ts->sym_id = -1;
    if (width == 2) {
        ts->signature = atom_str("h");
    } else if (width == 4) {
        ts->signature = atom_str("f");
    } else {
        ts->signature = atom_str("d");
    }
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_bfloat16_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_BFLOAT16;
    ts->int_flt_info.sign = 1;
    ts->int_flt_info.width = 2;
    ts->sym_id = -1;
    ts->signature = atom_str("b");
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_bool_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_BOOL;
    ts->signature = atom_str("z");
    ts->sym_id = -1;
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_str_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_STR;
    ts->signature = atom_str("u");
    ts->sym_id = -1;
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_any_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_ANY;
    ts->signature = atom_str("o");
    ts->sym_id = -1;
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static TypeSpec *_type_type_spec(void)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_TYPE;
    ts->signature = atom_str("Lstd/builtin.type;");
    ts->sym_id = -1;
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return ts;
}

static void build_class_types(HashMap *stbl)
{
    TypeSpec *type_ts = type_type_spec();
    TypeSpec *ts;

    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = hashmap_iter_entry(&it);
        if (sym->kind != SYM_CLASS && sym->kind != SYM_TRAIT) continue;
        if (sym->ts) continue; // already built

        ts = klass_type_spec("std/builtin", sym->name);
        ts->sym_id = sym->id;

        sym->ts = type_ts;
        ((KlassSymbol *)sym)->instance_ts = ts;
        log_debug("build class type '%s' for symbol '%s', %p", ts->klass_type.name, sym->name, ts);
    }
}

void install_builtin_types(HashMap *stbl)
{
    // Update builtin type specs with the provided symbol table
    TypeSpec *ts;
    KlassSymbol *sym;

    TypeSpec *type_ts;

    type_ts = type_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "type");
    if (sym) {
        type_ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = type_ts;
    }

    ts = int8_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "int8");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = uint8_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "uint8");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = int16_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "int16");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = uint16_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "uint16");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = int32_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "int32");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = uint32_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "uint32");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = int64_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "int64");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = uint64_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "uint64");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = bool_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "bool");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = str_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "str");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = any_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "any");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = float16_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "float16");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = float32_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "float32");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = float64_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "float64");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = bfloat16_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "bfloat16");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = klass_type_spec("std/builtin", "range");
    sym = (KlassSymbol *)stbl_get(stbl, "range");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = klass_type_spec("std/builtin", "list");
    sym = (KlassSymbol *)stbl_get(stbl, "list");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = klass_type_spec("std/builtin", "tuple");
    sym = (KlassSymbol *)stbl_get(stbl, "tuple");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = klass_type_spec("std/builtin", "slice");
    sym = (KlassSymbol *)stbl_get(stbl, "slice");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    ts = bytes_type_spec();
    sym = (KlassSymbol *)stbl_get(stbl, "bytes");
    if (sym) {
        ts->sym_id = sym->id;
        sym->ts = type_ts;
        sym->instance_ts = ts;
    }

    build_class_types(stbl);

    vector_foreach(ts, &type_list) {
        if (!ts) continue;
        if (ts->kind == TYPE_NO_TYPE || ts->kind == TYPE_VA_LIST || ts->kind == TYPE_BFLOAT16) {
            continue;
        }
        ASSERT(ts->type_id >= 0);
    }
}

void typespec_init(void)
{
    hashmap_init(&type_map, (HashMapEqualFunc)type_spec_equal);
    vector_init_ptr(&type_list);
    int type_id = 0;

    TypeSpec *ts;

    ts = _no_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(1, 1);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(1, 0);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(2, 1);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(2, 0);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(4, 1);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(4, 0);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(8, 1);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _int_type_spec(8, 0);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _bool_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _str_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _any_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _float_type_spec(2);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _float_type_spec(4);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _float_type_spec(8);
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _bfloat16_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ts = _type_type_spec();
    ts->type_id = type_id++;
    vector_push_back(&type_list, &ts);
    hashmap_put(&type_map, ts);

    ASSERT(vector_size(&type_list) == type_id);
}

static void __ts_free(TypeSpec *ts)
{
    if (!ts) return;

    switch (ts->kind) {
        case TYPE_GENERIC_REF: {
            vector_destroy(ts->generic_ref.args);
            break;
        }
        case TYPE_UNION: {
            vector_destroy(ts->union_type.args);
            break;
        }
        case TYPE_MANGLED: {
            vector_destroy(ts->mangled.args);
            break;
        }
        case TYPE_PROTO: {
            vector_destroy(ts->proto_type.args);
            break;
        }
        case TYPE_NO_TYPE:
        case TYPE_INT:
        case TYPE_ENUM:
        case TYPE_FLOAT:
        case TYPE_BFLOAT16:
        case TYPE_BOOL:
        case TYPE_STR:
        case TYPE_ANY:
        case TYPE_VA_LIST:
        case TYPE_TYPE:
        case TYPE_OPTIONAL:
        case TYPE_GENERIC_VAR:
        case TYPE_KLASS:
        case TYPE_PACKAGE: {
            // nothing
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    mm_free(ts);
}

void typespec_fini(void)
{
    hashmap_fini(&type_map, NULL, NULL);

    TypeSpec *ts;
    vector_foreach(ts, &type_list) {
        if (!ts) continue;
        __ts_free(ts);
    }
    vector_fini(&type_list);
}

TypeSpec *type_spec_intern(TypeSpec *ts)
{
    TypeSpec *old_ts = hashmap_get(&type_map, ts);
    if (old_ts) {
        ASSERT(old_ts->type_id >= 0);
        type_spec_free(ts);
        return old_ts;
    } else {
        void *old = hashmap_put(&type_map, ts);
        ASSERT(!old);
        ASSERT(ts->type_id < 0);
        ts->type_id = vector_size(&type_list);
        vector_push_back(&type_list, &ts);
        return ts;
    }
}

TypeSpec *klass_type_spec(char *path, char *name)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_KLASS;
    ts->klass_type.pkg = path;
    ts->klass_type.name = name;
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

static TypeSpec *mangled_type_spec(char *path, char *name, Vector *args)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_MANGLED;
    ts->mangled.path = path;
    ts->mangled.name = name;
    ts->mangled.args = type_spec_vec_copy(args);
    ts->sym_id = -1;
    ts->type_id = -1;
    /* interned: klc signatures keep mangled types alive in symbols, so they
     * must be owned by the type table (released by typespec_fini) */
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *func_type_spec(Vector *args, TypeSpec *ret)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_PROTO;
    ts->proto_type.args = args;
    ts->proto_type.ret = ret;
    ts->sym_id = -1;
    ts->type_id = -1;
    return ts;
}

TypeSpec *func_type_spec_intern(Vector *args, TypeSpec *ret)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_PROTO;
    ts->proto_type.args = args;
    ts->proto_type.ret = ret;
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *func_type_spec_from_arginfo(Vector *arg_infos, TypeSpec *ret)
{
    Vector *arg_types = vector_create_ptr();
    ArgInfo *arg_info;
    vector_foreach(arg_info, arg_infos) {
        if (!arg_info->ts) continue;
        vector_push_back(arg_types, &arg_info->ts);
    }
    return func_type_spec_intern(arg_types, ret);
}

TypeSpec *optional_type_spec(TypeSpec *src)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_OPTIONAL;
    ts->opt.src = src;
    ts->sym_id = -1;
    ts->type_id = -1;
    return ts;
}

TypeSpec *optional_type_spec_intern(TypeSpec *src)
{
    // no nested optional, e.g. 'T?' with 'T' bound to 'int?' is 'int?'
    if (src && src->kind == TYPE_OPTIONAL) {
        // 'src' may be a non-interned optional, e.g. the result of 'as'
        if (src->type_id >= 0) return src;
        TypeSpec *sub_src = src->opt.src;
        ASSERT(!sub_src || sub_src->type_id >= 0);
        return optional_type_spec_intern(sub_src);
    }

    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_OPTIONAL;
    ts->opt.src = src;
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *generic_var_type_spec(char *name, int index, int sym_id, char *owner)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_GENERIC_VAR;
    ts->generic_var.name = name;
    ts->generic_var.index = index;
    ts->sym_id = sym_id;
    ts->generic_var.owner = owner;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *generic_ref_type_spec(char *full_pkg, char *name, Vector *args, int sym_id)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_GENERIC_REF;
    ts->generic_ref.pkg = full_pkg;
    ts->generic_ref.name = name;
    ts->generic_ref.args = type_spec_vec_copy(args);
    ts->type_id = -1;
    ts->sym_id = sym_id;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *unresolved_type_spec(TypeIdent *pkg, TypeIdent name, Vector *args)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_UNRESOLVED;
    if (pkg) ts->unresolved.pkg = *pkg;
    ts->unresolved.name = name;
    ts->unresolved.args = args;
    ts->sym_id = -1;
    ts->type_id = -1;
    return ts;
}

TypeSpec *union_type_spec(TypeSpec *first, TypeSpec *second)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_UNION;
    ts->union_type.args = vector_create_ptr();
    if (first) vector_push_back(ts->union_type.args, &first);
    if (second) vector_push_back(ts->union_type.args, &second);
    ts->sym_id = -1;
    ts->type_id = -1;
    return ts;
}

void union_type_spec_add(TypeSpec *ts, TypeSpec *arg)
{
    if (ts->kind != TYPE_UNION) {
        return;
    }
    vector_push_back(ts->union_type.args, &arg);
}

Vector *type_spec_vec_copy(Vector *args)
{
    if (!args) return NULL;

    Vector *copy = vector_create_ptr();

    TypeSpec *arg;
    vector_foreach(arg, args) {
        if (!arg) continue;
        vector_push_back(copy, &arg);
    }

    return copy;
}

TypeSpec *va_list_type_spec(TypeSpec *src)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_VA_LIST;
    ts->va_list.src = src ?: any_type_spec();
    ts->sym_id = -1;
    ts->type_id = -1;
    return ts;
}

TypeSpec *va_list_type_spec_intern(TypeSpec *src)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_VA_LIST;
    ts->va_list.src = src ?: any_type_spec();
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *pkg_type_spec(char *path)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_PACKAGE;
    ts->pkg_path = atom(path);
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

TypeSpec *enum_type_spec(char *path, char *name)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_ENUM;
    ts->enum_type.pkg = atom(path);
    ts->enum_type.name = atom(name);
    ts->sym_id = -1;
    ts->type_id = -1;
    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

static int cmp_typespec_by_type_id(const void *a, const void *b)
{
    TypeSpec **ts1 = (TypeSpec **)a;
    TypeSpec **ts2 = (TypeSpec **)b;
    return (*ts1)->type_id - (*ts2)->type_id;
}

TypeSpec *union_type_spec_intern(Vector *args)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_UNION;
    ts->union_type.args = args;
    ts->sym_id = -1;
    ts->type_id = -1;

    // sort args by type_id to ensure uniqueness
    // so that Union[A, B] and Union[B, A] are the same

    vector_sort(args, cmp_typespec_by_type_id);

    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    return type_spec_intern(ts);
}

int type_is_some_klass(TypeSpec *ts, char *name)
{
    if (ts->kind != TYPE_KLASS) return 0;
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        KlassSymbol *klass_sym = (KlassSymbol *)sym;
        return !strcmp(klass_sym->name, name);
    } else {
        ASSERT(sym->kind == SYM_INSTANCE);
        InstanceSymbol *inst_sym = (InstanceSymbol *)sym;
        return !strcmp(inst_sym->origin->name, name);
    }
}

int match_type_spec(TypeSpec *ts, char *name, TypeSpec **it_ts, TypeSpec **arg_ts)
{
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return 0;

    Vector *bases;

    if (sym->kind == SYM_INSTANCE) {
        InstanceSymbol *inst_sym = (InstanceSymbol *)sym;
        Symbol *origin_sym = inst_sym->origin;
        bases = inst_sym->bases;

        if (!strcmp(origin_sym->name, name)) {
            // TODO:
            // ASSERT(vector_size(inst_sym->tp_args) == 1);
            if (it_ts) {
                *it_ts = inst_sym->instance_ts;
                log_info("%s itself type: %s", name, (*it_ts)->signature);
            }
            if (arg_ts) {
                *arg_ts = vector_get(inst_sym->tp_args, 0);
                log_info("%s argument type: %s", name, (*arg_ts)->signature);
            }
            return 1;
        }
    } else {
        KlassSymbol *klass_sym = (KlassSymbol *)sym;
        bases = &klass_sym->bases;
    }

    TypeSpec *base_ts;
    vector_foreach(base_ts, bases) {
        if (!base_ts) continue;
        if (match_type_spec(base_ts, name, it_ts, arg_ts)) return 1;
    }

    return 0;
}

int type_is_union_member(TypeSpec *union_ts, TypeSpec *mbr_ts)
{
    ASSERT(union_ts && mbr_ts);
    ASSERT(union_ts->kind == TYPE_UNION);

    /* Union members are resolved and interned before code generation, so their
       signatures are atoms: pointer identity decides equality exactly. */
    TypeSpec *member;
    vector_foreach(member, union_ts->union_type.args) {
        if (!member) continue;
        if (member == mbr_ts) return 1;
    }

    return 0;
}

int type_spec_to_str(TypeSpec *ts, Buffer *buf)
{
    if (!ts) return 0;

    TypeKind kind = ts->kind;
    switch (kind) {
        case TYPE_ENUM: {
            buf_write_char(buf, 'E');
            if (ts->enum_type.pkg) {
                buf_write_str(buf, ts->enum_type.pkg);
                buf_write_char(buf, '.');
            }
            buf_write_str(buf, ts->enum_type.name);
            buf_write_str(buf, ";");
            break;
        }
        case TYPE_INT: {
            if (ts->int_flt_info.width == 1) {
                char ch = ts->int_flt_info.sign ? 'c' : 'C';
                buf_write_char(buf, ch);
            } else if (ts->int_flt_info.width == 2) {
                char ch = ts->int_flt_info.sign ? 's' : 'S';
                buf_write_char(buf, ch);
            } else if (ts->int_flt_info.width == 4) {
                char ch = ts->int_flt_info.sign ? 'i' : 'I';
                buf_write_char(buf, ch);
            } else {
                char ch = ts->int_flt_info.sign ? 'j' : 'J';
                buf_write_char(buf, ch);
            }
            break;
        }
        case TYPE_FLOAT: {
            if (ts->int_flt_info.width == 2) {
                buf_write_char(buf, 'h');
            } else if (ts->int_flt_info.width == 4) {
                buf_write_char(buf, 'f');
            } else {
                buf_write_char(buf, 'd');
            }
            break;
        }
        case TYPE_BFLOAT16: {
            buf_write_char(buf, 'b');
            break;
        }
        case TYPE_STR: {
            buf_write_char(buf, 'u');
            break;
        }
        case TYPE_VA_LIST: {
            buf_write_str(buf, "...");
            type_spec_to_str(ts->va_list.src, buf);
            break;
        }
        case TYPE_NO_TYPE: {
            // do-nothing
            break;
        }
        case TYPE_BOOL: {
            buf_write_char(buf, 'z');
            break;
        }
        case TYPE_ANY: {
            buf_write_char(buf, 'o');
            break;
        }
        case TYPE_GENERIC_VAR: {
            buf_write_char(buf, 'T');
            // buf_write_str(buf, ts->generic_var.pkg);
            // buf_write_char(buf, ':');
            buf_write_str(buf, ts->generic_var.owner);
            buf_write_char(buf, ':');
            buf_write_str(buf, ts->generic_var.name);
            buf_write_char(buf, ';');
            break;
        }
        case TYPE_GENERIC_REF: {
            buf_write_char(buf, 'L');
            buf_write_str(buf, ts->generic_ref.pkg);
            buf_write_char(buf, '.');
            buf_write_str(buf, ts->generic_ref.name);
            if (vector_size(ts->generic_ref.args) > 0) {
                buf_write_char(buf, '<');
                TypeSpec *_ts;
                vector_foreach(_ts, ts->generic_ref.args) {
                    if (!_ts) continue;
                    type_spec_to_str(_ts, buf);
                }
                buf_write_char(buf, '>');
            }
            buf_write_char(buf, ';');
            break;
        }
        case TYPE_UNION: {
            buf_write_char(buf, 'U');
            TypeSpec *arg;
            vector_foreach(arg, ts->union_type.args) {
                if (!arg) continue;
                type_spec_to_str(arg, buf);
            }
            buf_write_char(buf, ';');
            break;
        }
        case TYPE_KLASS: {
            buf_write_char(buf, 'L');
            if (ts->klass_type.pkg) {
                buf_write_str(buf, ts->klass_type.pkg);
                buf_write_char(buf, '.');
            }
            buf_write_str(buf, ts->klass_type.name);
            buf_write_char(buf, ';');
            break;
        }
        case TYPE_PROTO: {
            buf_write_char(buf, '(');
            TypeSpec *arg;
            vector_foreach(arg, ts->proto_type.args) {
                if (!arg) continue;
                type_spec_to_str(arg, buf);
            }
            buf_write_char(buf, ')');
            type_spec_to_str(ts->proto_type.ret, buf);
            break;
        }
        case TYPE_TYPE: {
            buf_write_str(buf, "Lstd/builtin.type;");
            break;
        }
        case TYPE_OPTIONAL: {
            if (!ts->opt.src) {
                buf_write_str(buf, "_?");
            } else if (ts->opt.src->kind == TYPE_PROTO) {
                /* Parenthesize a function-type src: bare `(j)j?` would be
                 * indistinguishable from a function returning `int?`. */
                buf_write_char(buf, '(');
                type_spec_to_str(ts->opt.src, buf);
                buf_write_char(buf, ')');
                buf_write_char(buf, '?');
            } else {
                type_spec_to_str(ts->opt.src, buf);
                buf_write_char(buf, '?');
            }
            break;
        }
        case TYPE_PACKAGE: {
            buf_write_char(buf, 'P');
            buf_write_str(buf, ts->pkg_path);
            buf_write_char(buf, ';');
            break;
        }
        case TYPE_MANGLED: {
            buf_write_char(buf, 'L');
            if (ts->mangled.path) {
                buf_write_str(buf, ts->mangled.path);
                buf_write_char(buf, '.');
            }

            buf_write_str(buf, ts->mangled.name);

            if (vector_size(ts->mangled.args) > 0) {
                buf_write_char(buf, '<');

                TypeSpec *arg;
                vector_foreach(arg, ts->mangled.args) {
                    if (!arg) continue;
                    type_spec_to_str(arg, buf);
                }

                buf_write_char(buf, '>');
            }

            buf_write_char(buf, ';');
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    return 0;
}

static TypeSpec *__to_generic_ref_type(char *s, int len, Vector *args)
{
    char *dot = strchr(s, '.');
    char *path = NULL;
    char *type = NULL;
    if (dot) {
        path = atom_nstr(s, dot - s);
        type = atom_nstr(dot + 1, len - (dot - s) - 1);
    } else {
        type = atom_nstr(s, len);
    }
    return generic_ref_type_spec(path, type, args, -1);
}

static TypeSpec *__to_mangled_type(char *s, int len, Vector *args)
{
    char *dot = strchr(s, '.');
    char *path = NULL;
    char *type = NULL;
    if (dot) {
        path = atom_nstr(s, dot - s);
        type = atom_nstr(dot + 1, len - (dot - s) - 1);
    } else {
        type = atom_nstr(s, len);
    }

    if (args) {
        return mangled_type_spec(path, type, args);
    } else {
        /* the metatype shares its signature with the `type` keyword: decode as TYPE_TYPE */
        if (path && !strcmp(path, "std/builtin") && !strcmp(type, "type")) {
            return type_type_spec();
        }
        return klass_type_spec(path, type);
    }
}

static TypeSpec *__to_enum_type(char *s, int len)
{
    TypeSpec *ts = mm_alloc_obj(ts);
    ts->kind = TYPE_ENUM;
    ts->sym_id = -1;
    ts->type_id = -1;

    int dot = -1;
    for (int i = 0; i < len; i++) {
        if (s[i] == '.') dot = i;
    }

    if (dot >= 0) {
        ts->enum_type.pkg = atom_nstr(s, dot);
        ts->enum_type.name = atom_nstr(s + dot + 1, len - dot - 1);
    } else {
        ts->enum_type.name = atom_nstr(s, len);
    }

    BUF(buf);
    type_spec_to_str(ts, &buf);
    ts->signature = atom_nstr(BUF_STR(buf), BUF_LEN(buf));
    FINI_BUF(buf);
    hashmap_entry_init(&ts->hnode, type_spec_hash(ts));
    return type_spec_intern(ts);
}

static TypeSpec *__to_typespec(char **str)
{
    char *s = *str;

    if (!s || s[0] == 0) return NULL;

    char ch = *s;
    char *k, *k2;
    TypeSpec *ts = NULL;
    TypeSpec *arg;
    Vector *args;

    switch (ch) {
        case 'E': {
            s++;
            k = s;
            while (*s != ';' && *s != '\0') s++;
            ts = __to_enum_type(k, s - k);
            if (*s == ';') s++;
            break;
        }
        case 'L': {
            s++;
            k = s;
            while (*s != ';' && *s != '<' && *s != '\0') s++;
            k2 = s;

            args = NULL;
            int open = 0;
            if (*s == '<') {
                args = vector_create_ptr();
                s++;
                while (*s != '>' && *s != '\0') {
                    arg = __to_typespec(&s);
                    if (arg) {
                        vector_push_back(args, &arg);
                        if (arg->kind == TYPE_GENERIC_VAR) open = 1;
                    }
                }
                if (*s == '>') s++;
            }

            if (open) {
                ts = __to_generic_ref_type(k, k2 - k, args);
                vector_destroy(args);
            } else {
                if (vector_empty(args)) {
                    if (args) vector_destroy(args);
                    args = NULL;
                }
                ts = __to_mangled_type(k, k2 - k, args);
                if (args) vector_destroy(args);
            }

            if (*s == ';') s++;
            break;
        }
        case 'T': {
            s++;
            k = s;
            int len1 = 0;
            while (*s != ':' && *s != '\0') s++;
            len1 = s - k;
            s++; // skip ':'
            char *k2 = s;
            while (*s != ';' && *s != '\0') s++;
            char *owner = atom_nstr(k, len1);
            char *name = atom_nstr(k2, s - k2);
            ts = generic_var_type_spec(name, -1, -1, owner);
            if (*s == ';') s++;
            break;
        }
        case 'c': {
            ts = int8_type_spec();
            s++;
            break;
        }
        case 'C': {
            ts = uint8_type_spec();
            s++;
            break;
        }
        case 's': {
            ts = int16_type_spec();
            s++;
            break;
        }
        case 'S': {
            ts = uint16_type_spec();
            s++;
            break;
        }
        case 'i': {
            ts = int32_type_spec();
            s++;
            break;
        }
        case 'I': {
            ts = uint32_type_spec();
            s++;
            break;
        }
        case 'j': {
            ts = int64_type_spec();
            s++;
            break;
        }
        case 'J': {
            ts = uint64_type_spec();
            s++;
            break;
        }
        case 'u': {
            ts = str_type_spec();
            s++;
            break;
        }
        case 'z': {
            ts = bool_type_spec();
            s++;
            break;
        }
        case 'o': {
            ts = any_type_spec();
            s++;
            break;
        }
        case '.': {
            ASSERT(!strncmp(s, "...", 3));
            s += 3;
            TypeSpec *src = __to_typespec(&s);
            ASSERT(src);
            ts = va_list_type_spec_intern(src);
            break;
        }
        case 'U': {
            s++;
            args = vector_create_ptr();
            while (*s != ';' && *s != '\0') {
                arg = __to_typespec(&s);
                if (arg) vector_push_back(args, &arg);
            }
            if (*s == ';') s++;
            ts = union_type_spec_intern(args);
            break;
        }
        case 'h': {
            ts = float16_type_spec();
            s++;
            break;
        }
        case 'f': {
            ts = float32_type_spec();
            s++;
            break;
        }
        case 'd': {
            ts = float64_type_spec();
            s++;
            break;
        }
        case 'b': {
            ts = bfloat16_type_spec();
            s++;
            break;
        }
        case '(': {
            s++;
            if (*s == '(') {
                /* Grouped type: the writer parenthesizes an optional's
                 * function-type src (`((j)j)?`); the '?' suffix below
                 * then belongs unambiguously to the outer optional. */
                ts = __to_typespec(&s);
                if (*s == ')') s++;
                break;
            }
            Vector *args = vector_create_ptr();
            while (*s != ')' && *s != '\0') {
                arg = __to_typespec(&s);
                if (arg) vector_push_back(args, &arg);
            }
            if (*s == ')') s++;
            /* A void return writes nothing, so the string ends at ')'.
             * A '?' right after ')' belongs to the OUTER optional (old
             * klc artifacts spell `func(int)?` as `(j)?`), not to a
             * return type; ')' closes an enclosing group. */
            TypeSpec *ret = NULL;
            if (*s != '?' && *s != ')' && *s != '\0') ret = __to_typespec(&s);
            if (!ret) ret = no_type_spec();
            /* Intern so the proto has type_id >= 0: FIXUP_FUNC_PROTO feeds these
               param types to func_type_spec_intern as borrowed args, and intern
               dedup of an identical method signature frees the duplicate's args
               via type_spec_vec_free. A non-interned param proto would be freed
               while still live on the method's ArgInfo (use-after-free). */
            ts = func_type_spec_intern(args, ret);
            break;
        }
        default: {
            // UNREACHABLE();
            break;
        }
    }

    if (*s == '?') {
        ts = optional_type_spec_intern(ts);
        s++; // skip '?'
    }

    *str = s;
    return ts;
}

TypeSpec *type_spec_from_str(const char *s)
{
    ASSERT(s);
    if (strlen(s) == 0) return no_type_spec();
    return __to_typespec((char **)&s);
}

/* Decode one mangled type (see type_spec_to_str) into its source-level form.
   Display only: the mangled spelling stays the symbol identity. */
static void __friendly_type_print(char **str, Buffer *buf)
{
    char *s = *str;
    int is_func = (*s == '(');
    BUF(tmp);

    switch (*s) {
        case 'c':
            buf_write_str(&tmp, "int8");
            s++;
            break;
        case 'C':
            buf_write_str(&tmp, "uint8");
            s++;
            break;
        case 's':
            buf_write_str(&tmp, "int16");
            s++;
            break;
        case 'S':
            buf_write_str(&tmp, "uint16");
            s++;
            break;
        case 'i':
            buf_write_str(&tmp, "int32");
            s++;
            break;
        case 'I':
            buf_write_str(&tmp, "uint32");
            s++;
            break;
        case 'j':
            buf_write_str(&tmp, "int64");
            s++;
            break;
        case 'J':
            buf_write_str(&tmp, "uint64");
            s++;
            break;
        case 'h':
            buf_write_str(&tmp, "float16");
            s++;
            break;
        case 'f':
            buf_write_str(&tmp, "float32");
            s++;
            break;
        case 'd':
            buf_write_str(&tmp, "float64");
            s++;
            break;
        case 'b':
            buf_write_str(&tmp, "bfloat16");
            s++;
            break;
        case 'u':
            buf_write_str(&tmp, "str");
            s++;
            break;
        case 'z':
            buf_write_str(&tmp, "bool");
            s++;
            break;
        case 'o':
            buf_write_str(&tmp, "any");
            s++;
            break;
        case 'L':
        case 'E': {
            s++;
            char *k = s;
            while (*s != ';' && *s != '<' && *s != '\0') s++;
            buf_write_nstr(&tmp, k, s - k);
            if (*s == '<') {
                buf_write_char(&tmp, '[');
                s++;
                int i = 0;
                while (*s != '>' && *s != '\0') {
                    if (i != 0) buf_write_str(&tmp, ", ");
                    __friendly_type_print(&s, &tmp);
                    i++;
                }
                if (*s == '>') {
                    buf_write_char(&tmp, ']');
                    s++;
                }
            }
            if (*s == ';') s++;
            break;
        }
        case 'T': {
            s++;
            while (*s != ':' && *s != '\0') s++;
            if (*s == ':') s++;
            char *k = s;
            while (*s != ';' && *s != '\0') s++;
            buf_write_nstr(&tmp, k, s - k);
            if (*s == ';') s++;
            break;
        }
        case 'U': {
            s++;
            int i = 0;
            while (*s != ';' && *s != '\0') {
                if (i != 0) buf_write_str(&tmp, " | ");
                __friendly_type_print(&s, &tmp);
                i++;
            }
            if (*s == ';') s++;
            break;
        }
        case '(': {
            s++;
            if (*s == '(') {
                /* Grouped func src of an optional (`((j)j)?`): print the
                 * inner type; the '?' suffix below wraps it in parens. */
                __friendly_type_print(&s, &tmp);
                if (*s == ')') s++;
                break;
            }
            buf_write_str(&tmp, "func(");
            int i = 0;
            while (*s != ')' && *s != '\0') {
                if (i != 0) buf_write_str(&tmp, ", ");
                __friendly_type_print(&s, &tmp);
                i++;
            }
            if (*s == ')') {
                buf_write_char(&tmp, ')');
                s++;
            }
            if (*s != '?' && *s != ')' && *s != '\0') __friendly_type_print(&s, &tmp);
            break;
        }
        case 'P': {
            s++;
            char *k = s;
            while (*s != ';' && *s != '\0') s++;
            buf_write_nstr(&tmp, k, s - k);
            if (*s == ';') s++;
            break;
        }
        case '.': {
            if (!strncmp(s, "...", 3)) {
                buf_write_str(&tmp, "...");
                s += 3;
                __friendly_type_print(&s, &tmp);
            }
            break;
        }
        default: {
            buf_write_char(&tmp, *s);
            s++;
            break;
        }
    }

    int optional = 0;
    if (*s == '?') {
        optional = 1;
        s++;
    }

    /* `func(int)int?` would read as an optional return; parenthesize the func */
    if (optional && is_func) buf_write_char(buf, '(');
    buf_write_str(buf, BUF_STR(tmp));
    if (optional && is_func) buf_write_char(buf, ')');
    if (optional) buf_write_char(buf, '?');

    FINI_BUF(tmp);
    *str = s;
}

/* A klass name may carry mangled generic arguments, e.g. `list<j>` or
   `tuple<Lstd/builtin.list<j>;>`; print them as `list[int64]`,
   `tuple[list[int64]]`. A plain name is printed unchanged. */
void type_spec_name_print(const char *name, Buffer *buf)
{
    const char *lt = strchr(name, '<');
    if (!lt) {
        buf_write_str(buf, name);
        return;
    }

    buf_write_nstr(buf, name, lt - name);
    buf_write_char(buf, '[');
    char *s = (char *)lt + 1;
    int i = 0;
    while (*s != '>' && *s != '\0') {
        if (i != 0) buf_write_str(buf, ", ");
        __friendly_type_print(&s, buf);
        i++;
    }
    buf_write_char(buf, ']');
    /* a func name may carry a suffix after the args, e.g. `Iterator<j>:has_next` */
    if (*s == '>') s++;
    buf_write_str(buf, s);
}

/* Friendly rendering of a mangled symbol name for diagnostics; returns an
   interned string. A name without generic args is returned unchanged. */
char *type_spec_friendly_name(const char *name)
{
    if (!name || !strchr(name, '<')) return (char *)name;
    BUF(buf);
    type_spec_name_print(name, &buf);
    char *s = atom_str(BUF_STR(buf));
    FINI_BUF(buf);
    return s;
}

/* Friendly rendering of a full mangled type signature for diagnostics;
   returns an interned string. */
char *type_spec_friendly_signature(const char *sig)
{
    if (!sig || !*sig) return (char *)sig;
    BUF(buf);
    char *s = (char *)sig;
    __friendly_type_print(&s, &buf);
    char *r = atom_str(BUF_STR(buf));
    FINI_BUF(buf);
    return r;
}

void type_spec_print(TypeSpec *ts, Buffer *buf)
{
    if (!ts) return;

    if (ts->kind == TYPE_NO_TYPE) {
        buf_write_str(buf, "<NO-TYPE>");
    } else if (ts->kind == TYPE_ENUM) {
        Symbol *esym = get_symbol_by_id(ts->sym_id);
        buf_write_str(buf, esym->name);
    } else if (ts->kind == TYPE_INT) {
        if (!ts->int_flt_info.sign) {
            buf_write_char(buf, 'u');
        }
        buf_write_str(buf, "int");
        buf_write_int64_str(buf, ts->int_flt_info.width * 8);
    } else if (ts->kind == TYPE_STR) {
        buf_write_str(buf, "str");
    } else if (ts->kind == TYPE_VA_LIST) {
        buf_write_str(buf, "...");
        type_spec_print(ts->va_list.src, buf);
    } else if (ts->kind == TYPE_BOOL) {
        buf_write_str(buf, "bool");
    } else if (ts->kind == TYPE_ANY) {
        buf_write_str(buf, "any");
    } else if (ts->kind == TYPE_UNRESOLVED) {
        buf_write_str(buf, ts->unresolved.pkg.name);
        buf_write_char(buf, '.');
        buf_write_str(buf, ts->unresolved.name.name);
    } else if (ts->kind == TYPE_GENERIC_VAR) {
        buf_write_str(buf, ts->generic_var.owner);
        buf_write_char(buf, ':');
        buf_write_str(buf, ts->generic_var.name);
    } else if (ts->kind == TYPE_GENERIC_REF) {
        buf_write_str(buf, ts->generic_ref.pkg);
        buf_write_char(buf, '.');
        buf_write_str(buf, ts->generic_ref.name);
        if (vector_size(ts->generic_ref.args) > 0) {
            buf_write_char(buf, '[');
            TypeSpec *arg;
            int i__ = 0;
            vector_foreach(arg, ts->generic_ref.args) {
                if (!arg) continue;
                if (i__ != 0) buf_write_str(buf, ", ");
                type_spec_print(arg, buf);
            }
            buf_write_char(buf, ']');
        }
    } else if (ts->kind == TYPE_FLOAT) {
        buf_write_str(buf, "float");
        buf_write_int64_str(buf, ts->int_flt_info.width * 8);
    } else if (ts->kind == TYPE_BFLOAT16) {
        buf_write_str(buf, "bfloat16");
    } else if (ts->kind == TYPE_TYPE) {
        buf_write_str(buf, "type");
    } else if (ts->kind == TYPE_UNION) {
        TypeSpec *arg;
        int i = 0;
        vector_foreach(arg, ts->union_type.args) {
            if (!arg) continue;
            if (i != 0) buf_write_str(buf, " | ");
            type_spec_print(arg, buf);
            i++;
        }
    } else if (ts->kind == TYPE_KLASS) {
        if (ts->klass_type.pkg) {
            buf_write_str(buf, ts->klass_type.pkg);
            buf_write_char(buf, '.');
        }
        type_spec_name_print(ts->klass_type.name, buf);
    } else if (ts->kind == TYPE_PROTO) {
        buf_write_str(buf, "func(");
        TypeSpec *arg;
        vector_foreach(arg, ts->proto_type.args) {
            if (!arg) continue;
            if (i__ != 0) buf_write_str(buf, ", ");
            type_spec_print(arg, buf);
        }
        buf_write_char(buf, ')');
        type_spec_print(ts->proto_type.ret, buf);
    } else if (ts->kind == TYPE_OPTIONAL) {
        if (!ts->opt.src) {
            buf_write_str(buf, "_?");
        } else {
            /* without parens `func(int)int?` would read as an optional return type */
            int need_paren = (ts->opt.src->kind == TYPE_PROTO);
            if (need_paren) buf_write_char(buf, '(');
            type_spec_print(ts->opt.src, buf);
            if (need_paren) buf_write_char(buf, ')');
            buf_write_char(buf, '?');
        }
    } else if (ts->kind == TYPE_PACKAGE) {
        buf_write_str(buf, ts->pkg_path);
    } else if (ts->kind == TYPE_MANGLED) {
        buf_write_str(buf, ts->mangled.path);
        buf_write_char(buf, '.');
        buf_write_str(buf, ts->mangled.name);

        if (vector_size(ts->mangled.args) > 0) {
            buf_write_char(buf, '[');
            TypeSpec *arg;
            int i__ = 0;
            vector_foreach(arg, ts->mangled.args) {
                if (!arg) continue;
                if (i__ != 0) buf_write_str(buf, ", ");
                type_spec_print(arg, buf);
            }
            buf_write_char(buf, ']');
        }
    } else {
        UNREACHABLE();
    }
}

static void __typespec_str_print(char **str, Buffer *buf)
{
    char *s = *str;

    if (!s || s[0] == 0) {
        buf_write_str(buf, "unk");
        return;
    }

    char ch = *s;
    char *k;
    TypeSpec *ts;
    TypeSpec *arg;

    switch (ch) {
        case 'L': {
            s++;
            k = s;
            while (*s != ';' && *s != '<' && *s != '\0') s++;
            buf_write_nstr(buf, k, s - k);
            if (*s == '<') {
                buf_write_char(buf, '[');
                s++;
                int i = 0;
                while (*s != '>' && *s != '\0') {
                    if (i != 0) buf_write_str(buf, ", ");
                    __typespec_str_print(&s, buf);
                    i++;
                }
                if (*s == '>') {
                    buf_write_char(buf, ']');
                    s++;
                }
            }
            if (*s == ';') s++;
            break;
        }
        case 'T': {
            s++;
            while (*s != ':' && *s != '\0') s++;
            s++;
            char *k2 = s;
            while (*s != ';' && *s != '\0') s++;
            buf_write_nstr(buf, k2, s - k2);
            if (*s == ';') s++;
            break;
        }
        case 'U': {
            s++;
            int i = 0;
            while (*s != ';' && *s != '\0') {
                if (i != 0) buf_write_str(buf, " | ");
                __typespec_str_print(&s, buf);
                i++;
            }
            if (*s == ';') s++;
            break;
        }
        case 'c': {
            buf_write_str(buf, "int8");
            s++;
            break;
        }
        case 'C': {
            buf_write_str(buf, "uint8");
            s++;
            break;
        }
        case 's': {
            buf_write_str(buf, "int16");
            s++;
            break;
        }
        case 'S': {
            buf_write_str(buf, "uint16");
            s++;
            break;
        }
        case 'i': {
            buf_write_str(buf, "int32");
            s++;
            break;
        }
        case 'I': {
            buf_write_str(buf, "uint32");
            s++;
            break;
        }
        case 'j': {
            buf_write_str(buf, "int64");
            s++;
            break;
        }
        case 'J': {
            buf_write_str(buf, "uint64");
            s++;
            break;
        }
        case 'u': {
            buf_write_str(buf, "str");
            s++;
            break;
        }
        case 'z': {
            buf_write_str(buf, "bool");
            s++;
            break;
        }
        case 'o': {
            buf_write_str(buf, "object");
            s++;
            break;
        }
        case 'h': {
            buf_write_str(buf, "float16");
            s++;
            break;
        }
        case 'f': {
            buf_write_str(buf, "float32");
            s++;
            break;
        }
        case 'd': {
            buf_write_str(buf, "float64");
            s++;
            break;
        }
        case 'b': {
            buf_write_str(buf, "bfloat16");
            s++;
            break;
        }
        case '.': {
            if (!strncmp(s, "...", 3)) {
                buf_write_str(buf, "...");
                s += 3;
            }
            break;
        }
        case '(': {
            s++;
            buf_write_str(buf, "func(");
            int i = 0;
            while (*s != ')' && *s != '\0') {
                if (i != 0) buf_write_str(buf, ", ");
                __typespec_str_print(&s, buf);
                i++;
            }
            if (*s == ')') {
                buf_write_char(buf, ')');
                s++;
            }
            __typespec_str_print(&s, buf);
            break;
        }
        default: {
            // UNREACHABLE();
            buf_write_char(buf, ch);
            s++;
            break;
        }
    }

    *str = s;
}

void type_spec_str_print(char *s, Buffer *buf) { __typespec_str_print(&s, buf); }

char *mangle_type_name(char *base_name, Vector *tp_args)
{
    BUF(buf);
    buf_write_str(&buf, base_name);

    if (vector_size(tp_args) > 0) {
        buf_write_char(&buf, '<');
        TypeSpec *ts;
        vector_foreach(ts, tp_args) {
            type_spec_to_str(ts, &buf);
        }
        buf_write_char(&buf, '>');
    }

    char *mangled_name = atom_str(BUF_STR(buf));
    FINI_BUF(buf);
    return mangled_name;
}

static void type_spec_str_func_name(TypeSpec *ts, Buffer *buf)
{
    if (!ts) return;

    TypeKind kind = ts->kind;

    switch (kind) {
        case TYPE_OPTIONAL:
        case TYPE_ENUM:
        case TYPE_ANY: {
            type_spec_to_str(ts, buf);
            break;
        }
        case TYPE_INT: {
            if (ts->int_flt_info.width == 1) {
                char *s = ts->int_flt_info.sign ? "int8" : "uint8";
                buf_write_str(buf, s);
            } else if (ts->int_flt_info.width == 2) {
                char *s = ts->int_flt_info.sign ? "int16" : "uint16";
                buf_write_str(buf, s);
            } else if (ts->int_flt_info.width == 4) {
                char *s = ts->int_flt_info.sign ? "int32" : "uint32";
                buf_write_str(buf, s);
            } else {
                char *s = ts->int_flt_info.sign ? "int64" : "uint64";
                buf_write_str(buf, s);
            }
            break;
        }
        case TYPE_FLOAT: {
            if (ts->int_flt_info.width == 2) {
                buf_write_str(buf, "float16");
            } else if (ts->int_flt_info.width == 4) {
                buf_write_str(buf, "float32");
            } else {
                buf_write_str(buf, "float64");
            }
            break;
        }
        case TYPE_BFLOAT16: {
            buf_write_str(buf, "bfloat16");
            break;
        }
        case TYPE_STR: {
            buf_write_str(buf, "str");
            break;
        }
        case TYPE_BOOL: {
            buf_write_str(buf, "bool");
            break;
        }
        case TYPE_KLASS: {
            buf_write_str(buf, ts->klass_type.name);
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }
}

char *mangle_func_name(char *base_name, Vector *tp_args)
{
    BUF(buf);
    buf_write_str(&buf, base_name);

    if (vector_size(tp_args) > 0) {
        // Write a '_' separator BEFORE each type argument so that
        // multi-type-parameter generic functions mangle to readable,
        // unambiguous names, e.g.:
        //   abs[T]     @ [int64]          -> abs_int64
        //   pow[T, U]  @ [int64, int64]   -> pow_int64_int64
        // Without the per-arg separator, pow mangled to "pow_int64int64",
        // which never matched the manually instantiated symbol
        // "pow_int64_int64" in std/builtin, so generic-shell routing
        // silently fell back to instantiating the panic() shell body.
        TypeSpec *ts;
        vector_foreach(ts, tp_args) {
            if (!ts) continue;
            buf_write_char(&buf, '_');
            type_spec_str_func_name(ts, &buf);
        }
    }

    char *mangled_name = atom_str(BUF_STR(buf));
    FINI_BUF(buf);
    return mangled_name;
}

/*
 * Identifier-safe type-argument mangling for manual class-instantiation
 * routing. Unlike mangle_type_name(), which builds the internal descriptor
 * key (e.g. "list<j>"), this produces a name a user can actually declare as a
 * concrete class:
 *
 *   list[int]          -> list_int64
 *   dict[str, int]     -> dict_str_int64
 *   list[list[int]]    -> list_list_int64
 *   Box[int?]          -> Box_int64_opt
 *   tuple[int, str]    -> tuple_int64_str
 *
 * Returns 0 when the type has no identifier-safe spelling (an open type
 * variable, an unresolved or absent type), so the caller leaves the
 * instantiation erased instead of routing it.
 */
static int type_spec_str_class_name(TypeSpec *ts, Buffer *buf);

/* Write '_' + arg for every type argument, failing on the first non-mangleable one. */
static int class_name_args(Vector *args, Buffer *buf)
{
    TypeSpec *arg;
    vector_foreach(arg, args) {
        if (!arg) continue;
        buf_write_char(buf, '_');
        if (!type_spec_str_class_name(arg, buf)) return 0;
    }
    return 1;
}

static int type_spec_str_class_name(TypeSpec *ts, Buffer *buf)
{
    if (!ts) return 0;

    switch (ts->kind) {
        case TYPE_INT: {
            char *s;
            if (ts->int_flt_info.width == 1) {
                s = ts->int_flt_info.sign ? "int8" : "uint8";
            } else if (ts->int_flt_info.width == 2) {
                s = ts->int_flt_info.sign ? "int16" : "uint16";
            } else if (ts->int_flt_info.width == 4) {
                s = ts->int_flt_info.sign ? "int32" : "uint32";
            } else {
                s = ts->int_flt_info.sign ? "int64" : "uint64";
            }
            buf_write_str(buf, s);
            return 1;
        }
        case TYPE_FLOAT: {
            char *s;
            if (ts->int_flt_info.width == 2) {
                s = "float16";
            } else if (ts->int_flt_info.width == 4) {
                s = "float32";
            } else {
                s = "float64";
            }
            buf_write_str(buf, s);
            return 1;
        }
        case TYPE_BFLOAT16: {
            buf_write_str(buf, "bfloat16");
            return 1;
        }
        case TYPE_BOOL: {
            buf_write_str(buf, "bool");
            return 1;
        }
        case TYPE_STR: {
            buf_write_str(buf, "str");
            return 1;
        }
        case TYPE_ANY: {
            buf_write_str(buf, "any");
            return 1;
        }
        case TYPE_TYPE: {
            buf_write_str(buf, "type");
            return 1;
        }
        case TYPE_ENUM: {
            buf_write_str(buf, ts->enum_type.name);
            return 1;
        }
        case TYPE_KLASS: {
            /* A closed instantiation folds to a klass type whose symbol is an
               instance (e.g. tuple[int, str], list[int]); mangle it through its
               origin and bindings so nested arguments stay visible. */
            Symbol *sym = ts->sym_id >= 0 ? get_symbol_by_id(ts->sym_id) : NULL;
            if (sym && sym->kind == SYM_INSTANCE) {
                InstanceSymbol *inst = (InstanceSymbol *)sym;
                buf_write_str(buf, inst->origin->name);
                return class_name_args(inst->tp_args, buf);
            }
            buf_write_str(buf, ts->klass_type.name);
            return 1;
        }
        case TYPE_GENERIC_REF: {
            buf_write_str(buf, ts->generic_ref.name);
            return class_name_args(ts->generic_ref.args, buf);
        }
        case TYPE_MANGLED: {
            buf_write_str(buf, ts->mangled.name);
            return class_name_args(ts->mangled.args, buf);
        }
        case TYPE_OPTIONAL: {
            if (!type_spec_str_class_name(ts->opt.src, buf)) return 0;
            buf_write_str(buf, "_opt");
            return 1;
        }
        case TYPE_VA_LIST: {
            buf_write_str(buf, "valist_");
            return type_spec_str_class_name(ts->va_list.src, buf);
        }
        case TYPE_UNION: {
            buf_write_str(buf, "union");
            return class_name_args(ts->union_type.args, buf);
        }
        case TYPE_PROTO: {
            buf_write_str(buf, "func");
            if (!class_name_args(ts->proto_type.args, buf)) return 0;
            buf_write_char(buf, '_');
            return type_spec_str_class_name(ts->proto_type.ret, buf);
        }
        default: {
            /* TYPE_GENERIC_VAR (still open), TYPE_UNRESOLVED, TYPE_NO_TYPE,
               TYPE_PACKAGE: no identifier-safe spelling, do not route. */
            return 0;
        }
    }
}

char *mangle_class_name(char *base_name, Vector *tp_args)
{
    if (vector_size(tp_args) == 0) return NULL;

    BUF(buf);
    buf_write_str(&buf, base_name);

    if (!class_name_args(tp_args, &buf)) {
        FINI_BUF(buf);
        return NULL;
    }

    char *mangled_name = atom_str(BUF_STR(buf));
    FINI_BUF(buf);
    return mangled_name;
}

bool type_spec_equal_exact(TypeSpec *a, TypeSpec *b)
{
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;

    switch (a->kind) {
        case TYPE_KLASS: {
            return !strcmp(a->klass_type.name, b->klass_type.name) &&
                   !strcmp(a->klass_type.pkg, b->klass_type.pkg);
        }

        case TYPE_GENERIC_VAR: {
            if (a->generic_var.index != b->generic_var.index) return false;
            if (strcmp(a->generic_var.owner, b->generic_var.owner)) return false;
            if (strcmp(a->generic_var.pkg, b->generic_var.pkg)) return false;
            if (strcmp(a->generic_var.name, b->generic_var.name)) return false;
            return true;
        }

        case TYPE_GENERIC_REF: {
            if (strcmp(a->generic_ref.pkg, b->generic_ref.pkg)) return false;
            if (strcmp(a->generic_ref.name, b->generic_ref.name)) return false;
            if (vector_size(a->generic_ref.args) != vector_size(b->generic_ref.args)) return false;
            int size = vector_size(a->generic_ref.args);
            for (int i = 0; i < size; i++) {
                TypeSpec *arg_a = vector_get(a->generic_ref.args, i);
                TypeSpec *arg_b = vector_get(b->generic_ref.args, i);
                if (!type_spec_equal_exact(arg_a, arg_b)) return false;
            }
            return true;
        }

        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BFLOAT16: {
            return a->int_flt_info.width == b->int_flt_info.width &&
                   a->int_flt_info.sign == b->int_flt_info.sign;
        }

        case TYPE_ENUM: {
            return a->sym_id == b->sym_id;
        }

        case TYPE_NO_TYPE:
        case TYPE_BOOL:
        case TYPE_STR:
        case TYPE_ANY:
        case TYPE_TYPE: {
            return true;
        }

        case TYPE_OPTIONAL: {
            return type_spec_equal_exact(a->opt.src, b->opt.src);
        }

        case TYPE_VA_LIST: {
            return type_spec_equal_exact(a->va_list.src, b->va_list.src);
        }

        case TYPE_UNION: {
            int size = vector_size(a->union_type.args);
            if (size != vector_size(b->union_type.args)) return false;
            for (int i = 0; i < size; i++) {
                TypeSpec *arg_a = vector_get(a->union_type.args, i);
                TypeSpec *arg_b = vector_get(b->union_type.args, i);
                if (!type_spec_equal_exact(arg_a, arg_b)) return false;
            }
            return true;
        }

        case TYPE_PROTO: {
            if (!type_spec_equal_exact(a->proto_type.ret, b->proto_type.ret)) return false;
            int size = vector_size(a->proto_type.args);
            if (size != vector_size(b->proto_type.args)) return false;
            for (int i = 0; i < size; i++) {
                TypeSpec *arg_a = vector_get(a->proto_type.args, i);
                TypeSpec *arg_b = vector_get(b->proto_type.args, i);
                if (!type_spec_equal_exact(arg_a, arg_b)) return false;
            }
            return true;
        }

        default: {
            UNREACHABLE();
            return false;
        }
    }
}

int type_is_any_or_opt_any(TypeSpec *ts)
{
    if (ts->kind == TYPE_ANY) return 1;

    if (ts->kind == TYPE_OPTIONAL) {
        TypeSpec *src = ts->opt.src;
        // `nil` literal value type is optional with no src type.
        if (!src) return 0;
        if (src && src->kind == TYPE_ANY) return 1;
    }
    return 0;
}

int ts_symbol_is_klass(TypeSpec *ts)
{
    if (!ts) return 0;
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return 0;
    return sym->kind == SYM_CLASS;
}

int ts_symbol_is_trait(TypeSpec *ts)
{
    if (!ts) return 0;
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return 0;
    return sym->kind == SYM_TRAIT;
}

#ifdef __cplusplus
}
#endif
