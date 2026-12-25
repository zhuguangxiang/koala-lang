/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "klc.h"
#include "atom.h"
#include "buffer.h"
#include "slotid.h"
#include "version.h"

#ifdef __cplusplus
extern "C" {
#endif

/* hash node for data is unique */
typedef struct _ItemEntry {
    /* hash entry */
    HashMapEntry entry;
    /* item type */
    int type;
    /* item data */
    KlcConst *data;
    /* index of vector */
    uint16_t index;
} ItemEntry;

static int __const_equal(KlcConst *k1, KlcConst *k2)
{
    if (k1->type != k2->type) return 0;

    switch (k1->type) {
        case KLC_CONST_NONE: {
            return 1;
        }

        case KLC_CONST_INT: {
            if (k1->sign != k2->sign) return 0;
            if (k1->len != k2->len) return 0;
            return k1->ival == k2->ival;
        }

        case KLC_CONST_FLT: {
            if (k1->len != k2->len) return 0;
            return k1->fval == k2->fval;
        }

        case KLC_CONST_BF16: {
            /* bf16 has its own type byte; width is always 2 */
            return k1->fval == k2->fval;
        }

        case KLC_CONST_BOOL: {
            return k1->ival == k2->ival;
        }

        case KLC_CONST_BYTES:      // fall-through
        case KLC_CONST_ASCII:      // fall-through
        case KLC_CONST_UTF8:       // fall-through
        case KLC_CONST_SHORT_UTF8: // fall-through
        case KLC_CONST_SHORT_ASCII: {
            if (k1->sval == k2->sval) return 1;
            if (k1->len != k2->len) return 0;
            return !memcmp(k1->sval, k2->sval, k1->len);
        }

        case KLC_CONST_RANGE:
        case KLC_CONST_SLICE: {
            Vector *v1 = k1->val;
            Vector *v2 = k2->val;
            void *p1 = VECTOR_ITEMS(v1, uint16_t);
            void *p2 = VECTOR_ITEMS(v2, uint16_t);
            if (memcmp(p1, p2, 3 * sizeof(uint16_t))) return 0;
            return 1;
        }

        default: {
            UNREACHABLE();
        }
    }
}

static int __item_entry_equal(void *n1, void *n2)
{
    ItemEntry *e1 = (ItemEntry *)n1;
    ItemEntry *e2 = (ItemEntry *)n2;
    if (e1->type != e2->type) return 0;
    return __const_equal(e1->data, e2->data);
}

static void __item_entry_free(void *obj, void *arg) { free(obj); }

static unsigned int init_item_entry(ItemEntry *item, int type, KlcConst *data)
{
    uint64_t hash;

    if (data->type == KLC_CONST_RANGE || data->type == KLC_CONST_SLICE) {
        Vector *vec = data->val;
        uint16_t *raw = VECTOR_ITEMS(vec, uint16_t);
        hash = mem_hash(raw, sizeof(uint16_t) * 3);
    } else {
        hash = mem_hash(data, sizeof(KlcConst));
    }

    item->type = type;
    item->data = data;
    item->index = 0;
    hashmap_entry_init(item, hash);
    return 0;
}

static uint16_t __index(KlcFile *klc, int type, void *data)
{
    ItemEntry key;
    init_item_entry(&key, type, data);
    ItemEntry *res = hashmap_get(&klc->map, &key);
    return res ? res->index : 0;
}

static uint16_t __append(KlcFile *klc, int type, KlcConst *data)
{
    Vector *objs = klc->objs + type;
    vector_push_back(objs, &data);
    uint16_t index = vector_size(objs) - 1;
    ASSERT(index > 0);

    ItemEntry *e = malloc(sizeof(*e));
    init_item_entry(e, type, data);
    e->index = index;
    int res = hashmap_put_absent(&klc->map, e);
    ASSERT(res == 0);

    return index;
}

#define STR_TYPE(len)  ((len <= 255) ? KLC_CONST_SHORT_ASCII : KLC_CONST_ASCII)
#define UTF8_TYPE(len) ((len <= 255) ? KLC_CONST_SHORT_UTF8 : KLC_CONST_UTF8)

static uint16_t __add_none(KlcFile *klc, int type)
{
    KlcConst k = { .type = KLC_CONST_NONE };
    uint16_t idx = __index(klc, type, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, type, item);
    }
    return idx;
}

static uint16_t __add_bool(KlcFile *klc, int val, int type)
{
    KlcConst k = { .type = KLC_CONST_BOOL, .ival = val };
    uint16_t idx = __index(klc, type, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, type, item);
    }
    return idx;
}

static uint16_t __add_int(KlcFile *klc, uint64_t val, int sign, int width, int type)
{
    // 1,2,4,8 → 0,1,2,3
    int _width = __builtin_ctz(width);
    // 0=i, 1=u
    int _sign = sign ? 0 : 1;
    int ti = 0b1000 + (_sign << 2) + _width;

    KlcConst k = {
        .type = KLC_CONST_INT,
        .sign = sign,
        .len = width,
        .type_info = ti,
        .ival = val,
    };

    uint16_t idx = __index(klc, type, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, type, item);
    }
    return idx;
}

static uint16_t __add_float(KlcFile *klc, double val, int width, int ti, int ctype, int pool)
{
    KlcConst k = {
        .type = ctype,
        .len = width,
        .type_info = ti,
        .fval = val,
    };

    uint16_t idx = __index(klc, pool, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, pool, item);
    }
    return idx;
}

// support empty string, but not NULL
static uint16_t __add_str(KlcFile *klc, char *s, int len, int type)
{
    int _type = STR_TYPE(len);
    char *_s = len <= 0 ? "" : atom_nstr(s, len);
    KlcConst k = { .type = _type, .len = len, .sval = _s };
    uint16_t idx = __index(klc, type, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, type, item);
    }
    return idx;
}

static uint16_t __add_bytes(KlcFile *klc, char *s, int len, int type)
{
    KlcConst k = { .type = KLC_CONST_BYTES, .len = len, .sval = s };
    uint16_t idx = __index(klc, type, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        /* callers borrow the string (AST literal / mach pool); the const owns a copy */
        item->sval = malloc(len + 1);
        memcpy(item->sval, s, len);
        item->sval[len] = '\0';
        idx = __append(klc, type, item);
    }
    return idx;
}

uint16_t klc_add_none(KlcFile *klc) { return __add_none(klc, ITEM_CONST); }

uint16_t klc_add_int(KlcFile *klc, uint64_t val, int sign, int width)
{
    return __add_int(klc, val, sign, width, ITEM_CONST);
}

uint16_t klc_add_float(KlcFile *klc, double val, int width)
{
    /* IEEE float: ti derived from width (f16/f32/f64 -> 0b010001/10/11). */
    int ti = 0b010000 + __builtin_ctz(width);
    return __add_float(klc, val, width, ti, KLC_CONST_FLT, ITEM_CONST);
}

uint16_t klc_add_bfp16(KlcFile *klc, double val)
{
    /* bfloat16: width 2 but ti 0b010100 (TAG_BFLOAT16), not the f16 ti. */
    return __add_float(klc, val, 2, 0b010100, KLC_CONST_BF16, ITEM_CONST);
}

uint16_t klc_add_str(KlcFile *klc, char *s, int len) { return __add_str(klc, s, len, ITEM_CONST); }

// support empty string, but not NULL
uint16_t klc_add_utf8(KlcFile *klc, char *s, int len)
{
    int type = UTF8_TYPE(len);
    char *_s = len <= 0 ? "" : atom_nstr(s, len);
    KlcConst k = { .type = type, .len = len, .sval = _s };
    uint16_t idx = __index(klc, ITEM_CONST, &k);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = k;
        idx = __append(klc, ITEM_CONST, item);
    }
    return idx;
}

uint16_t klc_add_bytes(KlcFile *klc, char *s, int len)
{
    return __add_bytes(klc, s, len, ITEM_CONST);
}

uint16_t klc_add_code(KlcFile *klc, char *name, int flags, uint16_t num_locals,
                      uint16_t max_call_args, uint32_t start_pc, uint32_t num_insns)
{
    KlcCode *code = malloc(sizeof(*code));
    uint32_t name_index = klc_add_rt_str(klc, name, strlen(name));
    code->name_index = name_index;
    code->flags = (uint16_t)flags;
    code->nlocals = num_locals;
    code->max_call_args = max_call_args;
    code->start_pc = start_pc;
    code->num_insns = num_insns;
    vector_push_back(klc->objs + ITEM_CODE, &code);
    return vector_size(klc->objs + ITEM_CODE) - 1;
}

KlcCode *klc_get_code(KlcFile *klc, uint16_t index)
{
    Vector *code_objs = klc->objs + ITEM_CODE;
    if (index >= vector_size(code_objs)) return NULL;
    KlcCode *code = vector_get(code_objs, index);
    return code;
}

uint16_t klc_add_rt_none(KlcFile *klc) { return __add_none(klc, ITEM_RT_CONST); }

uint16_t klc_add_rt_bool(KlcFile *klc, int val) { return __add_bool(klc, val, ITEM_RT_CONST); }

uint16_t klc_add_rt_int(KlcFile *klc, uint64_t val, int sign, int width)
{
    return __add_int(klc, val, sign, width, ITEM_RT_CONST);
}

uint16_t klc_add_rt_float(KlcFile *klc, double val, int width)
{
    int ti = 0b010000 + __builtin_ctz(width);
    return __add_float(klc, val, width, ti, KLC_CONST_FLT, ITEM_RT_CONST);
}

uint16_t klc_add_rt_bfp16(KlcFile *klc, double val)
{
    return __add_float(klc, val, 2, 0b010100, KLC_CONST_BF16, ITEM_RT_CONST);
}

uint16_t klc_add_rt_str(KlcFile *klc, char *s, int len)
{
    return __add_str(klc, s, len, ITEM_RT_CONST);
}

uint16_t klc_add_rt_bytes(KlcFile *klc, char *s, int len)
{
    return __add_bytes(klc, s, len, ITEM_RT_CONST);
}

uint16_t klc_add_rt_tuple(KlcFile *klc, Vector *list)
{
    int size = vector_size(list);
    int type = KLC_CONST_TUPLE;
    if (size <= 255) {
        type = KLC_CONST_SHORT_TUPLE;
    }
    KlcConst *item = malloc(sizeof(*item));
    *item = (KlcConst){ .type = type, .len = size, .val = list };

    Vector *objs = klc->objs + ITEM_RT_CONST;
    vector_push_back(objs, &item);
    uint16_t index = vector_size(objs) - 1;
    ASSERT(index > 0);

    return index;
}

uint16_t klc_add_rt_range(KlcFile *klc, Vector *list)
{
    int len = vector_size(list);
    KlcConst key = { .type = KLC_CONST_RANGE, .len = len, .val = list };

    uint16_t idx = __index(klc, ITEM_RT_CONST, &key);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = key;
        idx = __append(klc, ITEM_RT_CONST, item);
    }
    return idx;
}

uint16_t klc_add_rt_slice(KlcFile *klc, Vector *list)
{
    int len = vector_size(list);
    KlcConst key = { .type = KLC_CONST_SLICE, .len = len, .val = list };

    uint16_t idx = __index(klc, ITEM_RT_CONST, &key);
    if (idx == 0) {
        KlcConst *item = malloc(sizeof(*item));
        *item = key;
        idx = __append(klc, ITEM_RT_CONST, item);
    }
    return idx;
}

uint16_t klc_add_rt_list(KlcFile *klc, Vector *list)
{
    int size = vector_size(list);
    int type = KLC_CONST_LIST;
    if (size <= 255) {
        type = KLC_CONST_SHORT_LIST;
    }
    KlcConst *item = malloc(sizeof(*item));
    *item = (KlcConst){ .type = type, .len = size, .val = list };

    Vector *objs = klc->objs + ITEM_RT_CONST;
    vector_push_back(objs, &item);
    uint16_t index = vector_size(objs) - 1;
    ASSERT(index > 0);

    return index;
}

uint16_t klc_add_rt_dict(KlcFile *klc, Vector *list)
{
    /*
     * Dicts are MUTABLE like lists, so identical literals must not be merged
     * into one const entry: every loadk site needs its own template object.
     * `list` holds pairwise uint16_t const indices (k0, v0, k1, v1, ...).
     */
    KlcConst *item = malloc(sizeof(*item));
    *item = (KlcConst){ .type = KLC_CONST_DICT, .len = vector_size(list), .val = list };

    Vector *objs = klc->objs + ITEM_RT_CONST;
    vector_push_back(objs, &item);
    uint16_t index = vector_size(objs) - 1;
    ASSERT(index > 0);

    return index;
}

void klc_add_import(KlcFile *klc, int kind, char *ns, char *kls, char *sym, int slot_index)
{
    KlcImport *imp = malloc(sizeof(*imp));
    imp->kind = kind;
    imp->ns_index = klc_add_rt_str(klc, ns, strlen(ns));
    if (kls) {
        imp->kls_index = klc_add_rt_str(klc, kls, strlen(kls));
    } else {
        imp->kls_index = 0;
    }
    imp->sym_index = klc_add_rt_str(klc, sym, strlen(sym));
    imp->slot_index = slot_index;
    vector_push_back(klc->objs + ITEM_IMPORT, &imp);
}

void klc_add_link(KlcFile *klc, char *path)
{
    uint16_t path_index = klc_add_rt_str(klc, path, strlen(path));
    vector_push_back(klc->objs + ITEM_LINK, &path_index);
}

void klc_add_bytecodes(KlcFile *klc, uint32_t size, uint8_t *codes)
{
    KlcByteCode *bc = malloc(sizeof(*bc));
    bc->size = size;
    bc->codes = malloc(size);
    memcpy(bc->codes, codes, size);
    vector_push_back(klc->objs + ITEM_BYTECODE, &bc);
}

KlcVar *klc_add_var(KlcFile *klc, char *name, char *type, uint16_t index, int flags)
{
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    len = strlen(type);
    uint16_t type_index = klc_add_str(klc, type, len);
    KlcVar *var = malloc(sizeof(*var));
    var->flags = flags;
    var->name_index = name_index;
    var->type_index = type_index;
    var->const_index = index;
    if (flags & KLC_FLAGS_CONST) {
        vector_push_back(klc->objs + ITEM_CONST_VAR, &var);
    } else {
        vector_push_back(klc->objs + ITEM_VAR, &var);
    }
    return var;
}

typedef struct _SlotDef {
    char *name;
    SlotId id;
} SlotDef;

#define TPSLOT(NAME, ID) { NAME, ID }

static SlotDef slotdefs[] = {
    TPSLOT("__eq__", SLOT_EQ),
    TPSLOT("__ne__", SLOT_NE),
    TPSLOT("__lt__", SLOT_LT),
    TPSLOT("__le__", SLOT_LE),
    TPSLOT("__gt__", SLOT_GT),
    TPSLOT("__ge__", SLOT_GE),

    TPSLOT("hash", SLOT_HASH),
    TPSLOT("fmt", SLOT_FMT),

    TPSLOT("iter", SLOT_ITER),
    TPSLOT("next", SLOT_NEXT),

    TPSLOT("len", SLOT_LEN),

    TPSLOT("__contains__", SLOT_CONTAINS),

    TPSLOT("__getitem__", SLOT_GET_ITEM),
    TPSLOT("__setitem__", SLOT_SET_ITEM),

    TPSLOT("__getslice__", SLOT_GET_SLICE),
    TPSLOT("__setslice__", SLOT_SET_SLICE),

    TPSLOT("__add__", SLOT_ADD),
    TPSLOT("__sub__", SLOT_SUB),
    TPSLOT("__mul__", SLOT_MUL),
    TPSLOT("__div__", SLOT_DIV),
    TPSLOT("__mod__", SLOT_MOD),
    TPSLOT("__neg__", SLOT_NEG),

    TPSLOT("__shl__", SLOT_SHL),
    TPSLOT("__shr__", SLOT_SHR),
    TPSLOT("__bitand__", SLOT_BIT_AND),
    TPSLOT("__bitor__", SLOT_BIT_OR),
    TPSLOT("__bitxor__", SLOT_BIT_XOR),
    TPSLOT("__bitnot__", SLOT_BIT_NOT),

    TPSLOT("__init__", SLOT_INIT),
    TPSLOT("__fini__", SLOT_FINI),

    TPSLOT("to_str", SLOT_STR),

    TPSLOT(NULL, 0),
};

static int klc_lookup_slot_id(const char *name)
{
    if (!name) return -1;

    for (SlotDef *slot = slotdefs; slot->name; slot++) {
        if (!strcmp(slot->name, name)) return slot->id;
    }

    return -1;
}

static KlcFunc *new_func(KlcFile *klc, char *name, char *ret_type, int flags)
{
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    len = ret_type ? strlen(ret_type) : 0;
    uint16_t ret_index = klc_add_str(klc, ret_type, len);
    KlcFunc *fn = malloc(sizeof(*fn));
    fn->filp = klc;
    fn->flags = flags;
    fn->name_index = name_index;
    fn->ret_type_index = ret_index;
    fn->code_index = 0;
    fn->slot_id = klc_lookup_slot_id(name);
    vector_init_ptr(&fn->args);
    vector_init_ptr(&fn->tps);
    vector_init_ptr(&fn->anns);
    void *empty = NULL;
    vector_push_back(&fn->args, &empty);
    vector_push_back(&fn->tps, &empty);
    vector_push_back(&fn->anns, &empty);
    return fn;
}

KlcFunc *klc_add_func(KlcFile *klc, char *name, char *ret_type, int flags)
{
    KlcFunc *fn = new_func(klc, name, ret_type, flags);
    vector_push_back(klc->objs + ITEM_FUNC, &fn);
    return fn;
}

int klc_func_add_arg(KlcFunc *fn, char *name, char *type, uint16_t index)
{
    KlcFile *klc = fn->filp;
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    len = strlen(type);
    uint16_t type_index = klc_add_str(klc, type, len);
    KlcArgument *arg = malloc(sizeof(*arg));
    arg->name_index = name_index;
    arg->type_index = type_index;
    arg->const_index = index;
    vector_push_back(&fn->args, &arg);
    return 0;
}

KlcTypeParam *klc_func_add_tp(KlcFunc *fn, char *name)
{
    KlcFile *klc = fn->filp;
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    KlcTypeParam *tp = malloc(sizeof(*tp));
    tp->name_index = name_index;
    tp->which = 0;
    tp->dfl_index = 0;

    vector_init(&tp->bounds, sizeof(uint16_t));
    uint16_t empty_index = 0;
    vector_push_back(&tp->bounds, &empty_index);

    vector_push_back(&fn->tps, &tp);
    return tp;
}

int klc_func_add_ann(KlcFunc *fn, char *name, char *key, char *value)
{
    KlcFile *klc = fn->filp;

    ASSERT(name);

    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);

    len = key ? strlen(key) : 0;
    uint16_t key_index = key ? klc_add_str(klc, key, len) : 0;

    len = value ? strlen(value) : 0;
    uint16_t value_index = value ? klc_add_str(klc, value, len) : 0;

    KlcAnnot *ann = malloc(sizeof(*ann));
    ann->name_index = name_index;
    ann->key_index = key_index;
    ann->value_index = value_index;
    vector_init_ptr(&ann->params);
    vector_push_back(&fn->anns, &ann);
    return 0;
}

int klc_func_add_ann_param(KlcFunc *fn, KlcAnnot *ann, char *key, int which, int64_t ival,
                           char *sval)
{
    KlcFile *klc = fn->filp;

    int len = key ? strlen(key) : 0;
    uint16_t key_index = key ? klc_add_str(klc, key, len) : 0;

    uint16_t sval_index = 0;
    if (which == 2 && sval) {
        len = strlen(sval);
        sval_index = klc_add_str(klc, sval, len);
    }

    KlcAnnotParam *param = malloc(sizeof(*param));
    param->key_index = key_index;
    param->which = which;
    param->ival = ival;
    param->sval_index = sval_index;
    vector_push_back(&ann->params, &param);
    return 0;
}

KlcKlass *klc_add_klass(KlcFile *klc, char *name, int flags)
{
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    KlcKlass *kls = malloc(sizeof(*kls));
    kls->filp = klc;
    kls->flags = flags;
    kls->name_index = name_index;
    vector_init_ptr(&kls->tps);
    vector_init_ptr(&kls->anns);
    vector_init(&kls->bases, sizeof(uint16_t));
    vector_init(&kls->pip, sizeof(uint16_t));
    vector_init(&kls->lro, sizeof(uint16_t));
    vector_init_ptr(&kls->fields);
    vector_init_ptr(&kls->methods);
    vector_init_ptr(&kls->intf_table);

    void *empty = NULL;
    vector_push_back(&kls->tps, &empty);
    vector_push_back(&kls->anns, &empty);
    vector_push_back(&kls->fields, &empty);
    vector_push_back(&kls->methods, &empty);
    vector_push_back(&kls->intf_table, &empty);

    uint16_t _empty = 0;
    vector_push_back(&kls->bases, &_empty);
    vector_push_back(&kls->pip, &_empty);
    vector_push_back(&kls->lro, &_empty);

    Vector *kls_objs = klc->objs + ITEM_CLASS;
    vector_push_back(kls_objs, &kls);
    return kls;
}

KlcTypeParam *klc_klass_add_tp(KlcKlass *kls, char *name)
{
    KlcFile *klc = kls->filp;
    KlcTypeParam *tp = malloc(sizeof(*tp));
    int len = strlen(name);
    tp->name_index = klc_add_str(klc, name, len);
    tp->which = 0;
    tp->dfl_index = 0;

    vector_init(&tp->bounds, sizeof(uint16_t));
    uint16_t empty_index = 0;
    vector_push_back(&tp->bounds, &empty_index);

    vector_push_back(&kls->tps, &tp);
    return tp;
}

KlcFunc *klc_klass_add_func(KlcKlass *kls, char *name, char *ret_type, int flags)
{
    KlcFile *klc = kls->filp;
    KlcFunc *fn = new_func(klc, name, ret_type, flags);
    vector_push_back(&kls->methods, &fn);
    return fn;
}

KlcVar *klc_klass_add_field(KlcKlass *kls, char *name, char *type, int flags)
{
    KlcFile *klc = kls->filp;
    int len = strlen(name);
    uint16_t name_index = klc_add_str(klc, name, len);
    len = strlen(type);
    uint16_t type_index = klc_add_str(klc, type, len);
    KlcVar *var = malloc(sizeof(*var));
    var->flags = flags;
    var->name_index = name_index;
    var->type_index = type_index;
    var->const_index = 0;
    vector_push_back(&kls->fields, &var);
    return var;
}

KlcIntfEntry *klc_klass_add_intf_entry(KlcKlass *kls)
{
    KlcFile *klc = kls->filp;
    KlcIntfEntry *entry = malloc(sizeof(*entry));
    entry->name_index = 0;
    vector_init(&entry->methods, sizeof(uint16_t));
    vector_init(&entry->parents, sizeof(uint16_t));
    vector_push_back(&kls->intf_table, &entry);
    return entry;
}

KlcEnum *klc_add_enum(KlcFile *klc, char *name)
{
    KlcEnum *enm = malloc(sizeof(*enm));
    enm->name_index = klc_add_str(klc, name, strlen(name));
    vector_init_ptr(&enm->mbrs);
    vector_push_back(klc->objs + ITEM_ENUM, &enm);
    return enm;
}

void klc_enum_add_value(KlcEnum *enm, uint16_t name_index, int64_t value)
{
    KlcEnumValue *member = malloc(sizeof(*member));
    member->name_index = name_index;
    member->value = value;
    vector_push_back(&enm->mbrs, &member);
}

static FILE *open_klc_file(const char *path, char *mode)
{
    FILE *fp = fopen(path, mode);
    if (fp == NULL) {
        const char *end = strrchr(path, '/');
        if (!end) return NULL;

        /* path contains directories, create them */
        BUF(cmd);
        buf_write_str(&cmd, "mkdir -p ");
        buf_write_nstr(&cmd, (char *)path, end - path);
        int status = system(BUF_STR(cmd));
        ASSERT(status == 0);
        FINI_BUF(cmd);

        /* reopen */
        fp = fopen(path, mode);
        if (fp == NULL) return NULL;
    }
    return fp;
}

static void write_bytes(KlcFile *klc, uint8_t *data, int len) { fwrite(data, 1, len, klc->filp); }
static void write_uint8(KlcFile *klc, uint8_t val) { fwrite(&val, 1, 1, klc->filp); }
static void write_uint16(KlcFile *klc, uint16_t val) { fwrite(&val, 1, 2, klc->filp); }
static void write_uint32(KlcFile *klc, uint32_t val) { fwrite(&val, 1, 4, klc->filp); }
static void write_uint64(KlcFile *klc, uint64_t val) { fwrite(&val, 1, 8, klc->filp); }
static void write_float(KlcFile *klc, double val) { fwrite(&val, 1, 8, klc->filp); }
static void write_int16(KlcFile *klc, int16_t val) { fwrite(&val, 1, 2, klc->filp); }

static void write_const(KlcFile *klc, KlcConst *item)
{
    write_uint8(klc, (uint8_t)item->type);

    switch (item->type) {
        case KLC_CONST_NONE: {
            break;
        }
        case KLC_CONST_INT: {
            write_uint8(klc, (uint8_t)item->len);
            write_uint8(klc, (uint8_t)item->sign);
            write_uint8(klc, (uint8_t)item->type_info);
            if (item->len == 1) {
                write_uint8(klc, (uint8_t)item->ival);
            } else if (item->len == 2) {
                write_uint16(klc, (uint16_t)item->ival);
            } else if (item->len == 4) {
                write_uint32(klc, (uint32_t)item->ival);
            } else if (item->len == 8) {
                write_uint64(klc, (uint64_t)item->ival);
            } else {
                UNREACHABLE();
            }
            break;
        }
        case KLC_CONST_BF16:
        case KLC_CONST_FLT: {
            write_uint8(klc, (uint8_t)item->len);
            write_uint8(klc, (uint8_t)item->type_info);
            write_float(klc, item->fval);
            break;
        }
        case KLC_CONST_BOOL: {
            write_uint8(klc, (uint8_t)item->ival);
            break;
        }
        case KLC_CONST_SHORT_ASCII:
        case KLC_CONST_SHORT_UTF8: {
            write_uint8(klc, (uint8_t)item->len);
            write_bytes(klc, (uint8_t *)item->sval, item->len);
            break;
        }
        case KLC_CONST_ASCII:
        case KLC_CONST_UTF8: {
            write_uint32(klc, (uint32_t)item->len);
            write_bytes(klc, (uint8_t *)item->sval, item->len);
            break;
        }
        case KLC_CONST_SHORT_TUPLE:
        case KLC_CONST_SHORT_LIST: {
            Vector *vec = item->val;
            int size = vector_size(vec);
            write_uint8(klc, (uint8_t)size);

            uint16_t item;
            vector_foreach(item, vec) {
                if (!item) continue;
                write_uint16(klc, item);
            }
            break;
        }
        case KLC_CONST_TUPLE:
        case KLC_CONST_LIST:
        case KLC_CONST_DICT: {
            Vector *vec = item->val;
            int size = vector_size(vec);
            write_uint32(klc, (uint32_t)size);

            uint16_t item;
            vector_foreach(item, vec) {
                if (!item) continue;
                write_uint16(klc, item);
            }
            break;
        }
        case KLC_CONST_RANGE:
        case KLC_CONST_SLICE: {
            Vector *vec = item->val;

            uint16_t item;
            vector_foreach(item, vec) {
                if (!item) continue;
                write_uint16(klc, item);
            }
            break;
        }
        case KLC_CONST_BYTES: {
            write_uint32(klc, (uint32_t)item->len);
            write_bytes(klc, (uint8_t *)item->sval, item->len);
            break;
        }
        case KLC_CONST_OBJECT: {
            break;
        }
        default: {
            break;
        }
    }
}

static void write_consts(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcConst *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_const(klc, item);
    }
}

static void write_vars(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);
    KlcVar *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->flags);
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->type_index);
        write_uint16(klc, item->const_index);
    }
}

static void write_args(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);
    KlcArgument *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->type_index);
        write_uint16(klc, item->const_index);
    }
}

static void write_tps(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);

    KlcTypeParam *item;
    vector_foreach(item, vec) {
        if (!item) continue;

        write_uint16(klc, item->name_index);
        write_uint8(klc, item->which);
        write_uint16(klc, item->dfl_index);

        size_t bsize = vector_size(&item->bounds) - 1;
        write_uint8(klc, (uint8_t)bsize);

        uint16_t bitem;
        vector_foreach(bitem, &item->bounds) {
            if (!bitem) continue;
            write_uint16(klc, bitem);
        }
    }
}

static void write_anns(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);
    KlcAnnot *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->key_index);
        write_uint16(klc, item->value_index);
        // write params
        size_t param_size = vector_size(&item->params);
        write_uint8(klc, (uint8_t)param_size);
        KlcAnnotParam *param;
        vector_foreach(param, &item->params) {
            write_uint16(klc, param->key_index);
            write_uint8(klc, param->which);
            if (param->which == 1) {
                // int value
                write_uint64(klc, (uint64_t)param->ival);
            } else if (param->which == 2) {
                // string value
                write_uint16(klc, param->sval_index);
            }
        }
    }
}

static void write_bases(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);
    uint16_t item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item);
    }
}

static void write_pip(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);
    uint16_t item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item);
    }
}

static void write_lro(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint8(klc, (uint8_t)size);
    uint16_t item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item);
    }
}

static void write_funcs(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcFunc *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->flags);
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->ret_type_index);
        write_uint16(klc, item->code_index);
        write_int16(klc, item->slot_id);
        write_args(klc, &item->args);
        write_tps(klc, &item->tps);
        write_anns(klc, &item->anns);
    }
}

static void write_intf_table(KlcFile *klc, Vector *vec)
{
    int size = vector_size(vec) - 1;
    ASSERT(size >= 0);
    write_uint16(klc, (uint16_t)size);

    KlcIntfEntry *item;
    vector_foreach(item, vec) {
        if (!item) continue;

        write_uint16(klc, item->name_index);

        int msize = vector_size(&item->methods);
        ASSERT(msize >= 0);
        write_uint16(klc, (uint16_t)msize);

        uint16_t mitem;
        vector_foreach(mitem, &item->methods) {
            write_uint16(klc, mitem);
        }

        int psize = vector_size(&item->parents);
        ASSERT(psize >= 0);
        write_uint16(klc, (uint16_t)psize);

        uint16_t pitem;
        vector_foreach(pitem, &item->parents) {
            write_uint16(klc, pitem);
        }
    }
}

static void write_classes(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);
    KlcKlass *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->flags);
        write_uint16(klc, item->name_index);
        write_tps(klc, &item->tps);
        write_bases(klc, &item->bases);
        write_pip(klc, &item->pip);
        write_lro(klc, &item->lro);
        write_vars(klc, &item->fields);
        write_funcs(klc, &item->methods);
        write_intf_table(klc, &item->intf_table);
    }
}

static void write_codes(KlcFile *klc, Vector *vec)
{
    uint32_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcCode *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->flags);
        write_uint16(klc, item->nlocals);
        write_uint16(klc, item->max_call_args);
        write_uint32(klc, item->start_pc);
        write_uint32(klc, item->num_insns);
    }
}

static void write_imports(KlcFile *klc, Vector *vec)
{
    uint32_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcImport *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint8(klc, item->kind);
        write_uint16(klc, item->ns_index);
        write_uint16(klc, item->kls_index);
        write_uint16(klc, item->sym_index);
        write_uint16(klc, item->slot_index);
    }
}

static void write_links(KlcFile *klc, Vector *vec)
{
    uint32_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    uint16_t item;
    vector_foreach(item, vec) {
        if (item == 0) continue;
        write_uint16(klc, item);
    }
}

static void write_bytecodes(KlcFile *klc, Vector *vec)
{
    uint32_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcByteCode *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint32(klc, item->size);
        fwrite(item->codes, 1, item->size, klc->filp);
    }
}

static void write_lineinfos(KlcFile *klc, Vector *vec)
{
    uint32_t size = vector_size(vec) - 1;
    write_uint16(klc, (uint16_t)size);

    KlcLineInfo *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint32(klc, item->pc);
        write_uint32(klc, item->line);
        write_uint16(klc, item->col);
        write_uint16(klc, item->name_index);
    }
}

static void write_inline_sites(KlcFile *klc, Vector *vec)
{
    write_uint32(klc, vector_size(vec) - 1);

    KlcInlineSite *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->func_index);
        write_uint16(klc, item->file_index);
        write_uint32(klc, item->line);
        write_uint32(klc, item->parent);
    }
}

static void write_inline_pcs(KlcFile *klc, Vector *vec)
{
    write_uint32(klc, vector_size(vec) - 1);

    KlcInlinePc *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint32(klc, item->pc);
        write_uint32(klc, item->site);
    }
}

static void write_local_names(KlcFile *klc, Vector *vec)
{
    write_uint32(klc, vector_size(vec) - 1);

    KlcLocalName *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->code_index);
        write_uint16(klc, item->name_index);
        write_uint16(klc, item->slot);
    }
}

static void write_enum_mbrs(KlcFile *klc, Vector *vec)
{
    size_t size = vector_size(vec);
    write_uint16(klc, (uint16_t)size);

    KlcEnumValue *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        write_uint16(klc, item->name_index);
        write_uint64(klc, (uint64_t)item->value);
    }
}

static void write_enums(KlcFile *klc, Vector *vec)
{
    uint16_t size = (uint16_t)(vector_size(vec) - 1);
    write_uint16(klc, size);

    KlcEnum *enm;
    vector_foreach(enm, vec) {
        if (!enm) continue;
        write_uint16(klc, enm->name_index);
        write_enum_mbrs(klc, &enm->mbrs);
    }
}

int write_klc_file(KlcFile *klc)
{
    FILE *fp = open_klc_file(klc->path, "w");
    klc->filp = fp;

    write_bytes(klc, klc->magic, 4);
    write_uint32(klc, klc->version);
    write_uint16(klc, klc->num_rt_consts);
    write_uint16(klc, klc->pkg_path_index);
    write_uint8(klc, klc->endian);
    write_uint8(klc, klc->padding[0]);
    write_uint8(klc, klc->padding[1]);
    write_uint8(klc, klc->padding[2]);

    write_consts(klc, klc->objs + ITEM_RT_CONST);
    write_imports(klc, klc->objs + ITEM_IMPORT);
    write_links(klc, klc->objs + ITEM_LINK);
    write_codes(klc, klc->objs + ITEM_CODE);
    write_bytecodes(klc, klc->objs + ITEM_BYTECODE);
    write_consts(klc, klc->objs + ITEM_CONST);
    write_vars(klc, klc->objs + ITEM_VAR);
    write_vars(klc, klc->objs + ITEM_CONST_VAR);
    write_funcs(klc, klc->objs + ITEM_FUNC);
    write_classes(klc, klc->objs + ITEM_CLASS);
    write_lineinfos(klc, klc->objs + ITEM_LINEINFO);
    write_enums(klc, klc->objs + ITEM_ENUM);
    // appended at the end: a file written before has none
    write_inline_sites(klc, klc->objs + ITEM_INLINE_SITE);
    write_inline_pcs(klc, klc->objs + ITEM_INLINE_PC);
    write_local_names(klc, klc->objs + ITEM_LOCAL_NAME);

    fclose(fp);
    return 0;
}

static void read_bytes(KlcFile *klc, uint8_t *data, int len) { fread(data, 1, len, klc->filp); }
static void read_uint8(KlcFile *klc, uint8_t *val) { fread(val, 1, 1, klc->filp); }
static void read_uint16(KlcFile *klc, uint16_t *val) { fread(val, 1, 2, klc->filp); }
static void read_uint32(KlcFile *klc, uint32_t *val) { fread(val, 1, 4, klc->filp); }
static void read_uint64(KlcFile *klc, uint64_t *val) { fread(val, 1, 8, klc->filp); }
static void read_float(KlcFile *klc, double *val) { fread(val, 1, 8, klc->filp); }
static void read_int16(KlcFile *klc, int16_t *val) { fread(val, 1, 2, klc->filp); }

static void read_const(KlcFile *klc, Vector *vec)
{
    int type;
    int len;
    int sign = 0;
    uint64_t ival;
    char *sval;
    double fval;
    KlcConst *item;

    type = 0;
    read_uint8(klc, (uint8_t *)&type);
    item = malloc(sizeof(*item));
    /* the switch below only fills the fields of the active case */
    *item = (KlcConst){ .type = type };
    vector_push_back(vec, &item);

    switch (type) {
        case KLC_CONST_NONE: {
            break;
        }
        case KLC_CONST_INT: {
            len = 0;
            ival = 0;
            read_uint8(klc, (uint8_t *)&len);
            item->len = len;
            read_uint8(klc, (uint8_t *)&sign);
            item->sign = sign;
            int type_info = 0;
            read_uint8(klc, (uint8_t *)&type_info);
            item->type_info = type_info;
            if (len == 1) {
                read_uint8(klc, (uint8_t *)&ival);
            } else if (len == 2) {
                read_uint16(klc, (uint16_t *)&ival);
            } else if (len == 4) {
                read_uint32(klc, (uint32_t *)&ival);
            } else if (len == 8) {
                read_uint64(klc, (uint64_t *)&ival);
            } else {
                UNREACHABLE();
            }

            if (sign && len < 8) {
                switch (len) {
                    case 1:
                        ival = (uint64_t)(int8_t)ival;
                        break;
                    case 2:
                        ival = (uint64_t)(int16_t)ival;
                        break;
                    case 4:
                        ival = (uint64_t)(int32_t)ival;
                        break;
                }
            }

            item->ival = ival;
            break;
        }
        case KLC_CONST_BF16:
        case KLC_CONST_FLT: {
            fval = 0.0;
            len = 0;
            read_uint8(klc, (uint8_t *)&len);
            item->len = len;
            int type_info = 0;
            read_uint8(klc, (uint8_t *)&type_info);
            item->type_info = type_info;
            item->sign = 1; /* float is always signed */
            read_float(klc, &fval);
            item->fval = fval;
            break;
        }
        case KLC_CONST_BOOL: {
            int bool_val = 0;
            read_uint8(klc, (uint8_t *)&bool_val);
            item->ival = bool_val;
            break;
        }
        case KLC_CONST_SHORT_ASCII:
        case KLC_CONST_SHORT_UTF8: {
            len = 0;
            read_uint8(klc, (uint8_t *)&len);
            char mem[256];
            read_bytes(klc, (uint8_t *)mem, len);
            item->len = len;
            item->sval = (len <= 0 ? "" : atom_nstr(mem, len));
            break;
        }
        case KLC_CONST_ASCII:
        case KLC_CONST_UTF8: {
            len = 0;
            read_uint32(klc, (uint32_t *)&len);
            sval = malloc(len + 1);
            read_bytes(klc, (uint8_t *)sval, len);
            sval[len] = 0;
            item->len = len;
            item->sval = (len <= 0 ? "" : atom_nstr(sval, len));
            free(sval);
            break;
        }
        case KLC_CONST_SHORT_TUPLE:
        case KLC_CONST_SHORT_LIST: {
            len = 0;
            read_uint8(klc, (uint8_t *)&len);
            Vector *_vec = vector_create_ptr();
            for (int i = 0; i < len; i++) {
                int index = 0;
                read_uint16(klc, (uint16_t *)&index);
                KlcConst *kc = klc_get_rt_const(klc, index);
                vector_push_back(_vec, &kc);
            }
            item->len = len;
            item->val = _vec;
            break;
        }
        case KLC_CONST_TUPLE:
        case KLC_CONST_LIST:
        case KLC_CONST_DICT: {
            len = 0;
            read_uint32(klc, (uint32_t *)&len);
            Vector *_vec = vector_create_ptr();
            for (int i = 0; i < len; i++) {
                int index = 0;
                read_uint16(klc, (uint16_t *)&index);
                KlcConst *kc = klc_get_rt_const(klc, index);
                vector_push_back(_vec, &kc);
            }
            item->len = len;
            item->val = _vec;
            break;
        }
        case KLC_CONST_RANGE:
        case KLC_CONST_SLICE: {
            Vector *_vec = vector_create_ptr();
            item->len = 3;
            for (int i = 0; i < 3; i++) {
                int index = 0;
                read_uint16(klc, (uint16_t *)&index);
                KlcConst *kc = klc_get_rt_const(klc, index);
                vector_push_back(_vec, &kc);
            }
            item->val = _vec;
            break;
        }
        case KLC_CONST_BYTES: {
            len = 0;
            read_uint32(klc, (uint32_t *)&len);
            char *sval = malloc(len + 1);
            read_bytes(klc, (uint8_t *)sval, len);
            sval[len] = 0;
            item->len = len;
            item->sval = sval;
            break;
        }
        default: {
            break;
        }
    }
}

static void read_consts(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    for (int i = 0; i < size; i++) {
        read_const(klc, vec);
    }
}

static void read_vars(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcVar *var;
    for (int i = 0; i < size; i++) {
        var = malloc(sizeof(*var));
        vector_push_back(vec, &var);
        read_uint16(klc, &var->flags);
        read_uint16(klc, &var->name_index);
        read_uint16(klc, &var->type_index);
        read_uint16(klc, &var->const_index);
    }
}

static void read_args(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    KlcArgument *arg;
    for (int i = 0; i < size; i++) {
        arg = malloc(sizeof(*arg));
        vector_push_back(vec, &arg);
        read_uint16(klc, &arg->name_index);
        read_uint16(klc, &arg->type_index);
        read_uint16(klc, &arg->const_index);
    }
}

static void read_tps(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    int bsize = 0;
    KlcTypeParam *tp;
    for (int i = 0; i < size; i++) {
        tp = malloc(sizeof(*tp));
        vector_init(&tp->bounds, sizeof(uint16_t));
        uint16_t empty_index = 0;
        vector_push_back(&tp->bounds, &empty_index);
        vector_push_back(vec, &tp);

        read_uint16(klc, &tp->name_index);
        read_uint8(klc, &tp->which);
        read_uint16(klc, &tp->dfl_index);
        read_uint8(klc, (uint8_t *)&bsize);
        for (int j = 0; j < bsize; j++) {
            uint16_t bitem = 0;
            read_uint16(klc, &bitem);
            vector_push_back(&tp->bounds, &bitem);
        }
    }
}

static void read_anns(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    KlcAnnot *ann;
    for (int i = 0; i < size; i++) {
        ann = malloc(sizeof(*ann));
        vector_init_ptr(&ann->params);
        vector_push_back(vec, &ann);
        read_uint16(klc, &ann->name_index);
        read_uint16(klc, &ann->key_index);
        read_uint16(klc, &ann->value_index);
        // read params
        int param_size = 0;
        read_uint8(klc, (uint8_t *)&param_size);
        for (int j = 0; j < param_size; j++) {
            KlcAnnotParam *param = malloc(sizeof(*param));
            param->ival = 0;
            param->sval_index = 0;
            read_uint16(klc, &param->key_index);
            read_uint8(klc, &param->which);
            if (param->which == 1) {
                // int value
                uint64_t val;
                read_uint64(klc, &val);
                param->ival = (int64_t)val;
            } else if (param->which == 2) {
                // string value
                read_uint16(klc, &param->sval_index);
            }
            vector_push_back(&ann->params, &param);
        }
    }
}

static void read_bases(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    uint16_t item;
    for (int i = 0; i < size; i++) {
        read_uint16(klc, &item);
        vector_push_back(vec, &item);
    }
}

static void read_pip(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    uint16_t item;
    for (int i = 0; i < size; i++) {
        read_uint16(klc, &item);
        vector_push_back(vec, &item);
    }
}

static void read_lro(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint8(klc, (uint8_t *)&size);

    uint16_t item;
    for (int i = 0; i < size; i++) {
        read_uint16(klc, &item);
        vector_push_back(vec, &item);
    }
}

static void read_intf_table(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcIntfEntry *entry;
    for (int i = 0; i < size; i++) {
        entry = malloc(sizeof(*entry));
        vector_init(&entry->methods, sizeof(uint16_t));
        vector_init(&entry->parents, sizeof(uint16_t));
        vector_push_back(vec, &entry);

        read_uint16(klc, &entry->name_index);

        int msize = 0;
        read_uint16(klc, (uint16_t *)&msize);
        for (int j = 0; j < msize; j++) {
            uint16_t method_index = 0;
            read_uint16(klc, &method_index);
            vector_push_back(&entry->methods, &method_index);
        }

        int psize = 0;
        read_uint16(klc, (uint16_t *)&psize);
        for (int j = 0; j < psize; j++) {
            uint16_t parent_index = 0;
            read_uint16(klc, &parent_index);
            vector_push_back(&entry->parents, &parent_index);
        }
    }
}

static void read_funcs(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcFunc *fn;
    for (int i = 0; i < size; i++) {
        fn = malloc(sizeof(*fn));
        fn->filp = klc;
        vector_init_ptr(&fn->args);
        vector_init_ptr(&fn->tps);
        vector_init_ptr(&fn->anns);
        vector_push_back(vec, &fn);
        read_uint16(klc, &fn->flags);
        read_uint16(klc, &fn->name_index);
        read_uint16(klc, &fn->ret_type_index);
        read_uint16(klc, &fn->code_index);
        read_int16(klc, &fn->slot_id);
        void *empty = NULL;
        vector_push_back(&fn->args, &empty);
        vector_push_back(&fn->tps, &empty);
        vector_push_back(&fn->anns, &empty);
        read_args(klc, &fn->args);
        read_tps(klc, &fn->tps);
        read_anns(klc, &fn->anns);
    }
}

static void read_classes(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcKlass *kls;
    for (int i = 0; i < size; i++) {
        kls = malloc(sizeof(*kls));
        kls->filp = klc;
        vector_init_ptr(&kls->tps);
        vector_init_ptr(&kls->anns);
        vector_init(&kls->bases, sizeof(uint16_t));
        vector_init(&kls->pip, sizeof(uint16_t));
        vector_init(&kls->lro, sizeof(uint16_t));
        vector_init_ptr(&kls->fields);
        vector_init_ptr(&kls->methods);
        vector_init_ptr(&kls->intf_table);

        vector_push_back(vec, &kls);

        read_uint16(klc, &kls->flags);
        read_uint16(klc, &kls->name_index);

        void *empty = NULL;
        vector_push_back(&kls->tps, &empty);
        vector_push_back(&kls->anns, &empty);
        vector_push_back(&kls->fields, &empty);
        vector_push_back(&kls->methods, &empty);
        vector_push_back(&kls->intf_table, &empty);

        uint16_t _empty = 0;
        vector_push_back(&kls->bases, &_empty);
        vector_push_back(&kls->pip, &_empty);
        vector_push_back(&kls->lro, &_empty);

        read_tps(klc, &kls->tps);
        // read_anns(klc, &kls->anns);
        read_bases(klc, &kls->bases);
        read_pip(klc, &kls->pip);
        read_lro(klc, &kls->lro);
        read_vars(klc, &kls->fields);
        read_funcs(klc, &kls->methods);
        read_intf_table(klc, &kls->intf_table);
    }
}

static void read_imports(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcImport *imp;
    for (int i = 0; i < size; i++) {
        imp = malloc(sizeof(*imp));
        vector_push_back(vec, &imp);
        read_uint8(klc, &imp->kind);
        read_uint16(klc, &imp->ns_index);
        read_uint16(klc, &imp->kls_index);
        read_uint16(klc, &imp->sym_index);
        read_uint16(klc, &imp->slot_index);
    }
}

static void read_links(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    uint16_t link_index;
    for (int i = 0; i < size; i++) {
        read_uint16(klc, &link_index);
        vector_push_back(vec, &link_index);
    }
}

static void read_codes(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcCode *code;
    for (int i = 0; i < size; i++) {
        code = malloc(sizeof(*code));
        vector_push_back(vec, &code);
        read_uint16(klc, &code->name_index);
        read_uint16(klc, &code->flags);
        read_uint16(klc, &code->nlocals);
        read_uint16(klc, &code->max_call_args);
        read_uint32(klc, &code->start_pc);
        read_uint32(klc, &code->num_insns);
    }
}

static void read_bytecodes(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcByteCode *bc;
    for (int i = 0; i < size; i++) {
        bc = malloc(sizeof(*bc));
        vector_push_back(vec, &bc);
        read_uint32(klc, &bc->size);
        uint8_t *data = malloc(bc->size);
        fread(data, 1, bc->size, klc->filp);
        bc->codes = data;
    }
}

static int check_header(KlcFile *klc)
{
    if (memcmp(klc->magic, "klc", 4) != 0) {
        fprintf(stderr, "Invalid klc file: magic mismatch\n");
        return -1;
    }

    // TODO:
    // if (klc->version != KOALA_VERSION) {
    //     fprintf(stderr, "klc version %u is not supported by this Koala version %u\n",
    //     klc->version, KOALA_VERSION);
    //     return -1;
    // }

    return 0;
}

static void read_lineinfos(KlcFile *klc, Vector *vec)
{
    int size = 0;
    read_uint16(klc, (uint16_t *)&size);

    KlcLineInfo *info;
    for (int i = 0; i < size; i++) {
        info = malloc(sizeof(*info));
        vector_push_back(vec, &info);
        read_uint32(klc, &info->pc);
        read_uint32(klc, &info->line);
        read_uint16(klc, &info->col);
        read_uint16(klc, &info->name_index);
    }
}

/* the count is 0 at the end of a file written before the inlined sites */
static void read_inline_sites(KlcFile *klc, Vector *vec)
{
    uint32_t size = 0;
    read_uint32(klc, &size);

    for (uint32_t i = 0; i < size; i++) {
        KlcInlineSite *item = malloc(sizeof(*item));
        vector_push_back(vec, &item);
        read_uint16(klc, &item->func_index);
        read_uint16(klc, &item->file_index);
        read_uint32(klc, &item->line);
        read_uint32(klc, &item->parent);
    }
}

static void read_inline_pcs(KlcFile *klc, Vector *vec)
{
    uint32_t size = 0;
    read_uint32(klc, &size);

    for (uint32_t i = 0; i < size; i++) {
        KlcInlinePc *item = malloc(sizeof(*item));
        vector_push_back(vec, &item);
        read_uint32(klc, &item->pc);
        read_uint32(klc, &item->site);
    }
}

static void read_local_names(KlcFile *klc, Vector *vec)
{
    uint32_t size = 0;
    read_uint32(klc, &size);

    for (uint32_t i = 0; i < size; i++) {
        KlcLocalName *item = malloc(sizeof(*item));
        vector_push_back(vec, &item);
        read_uint16(klc, &item->code_index);
        read_uint16(klc, &item->name_index);
        read_uint16(klc, &item->slot);
    }
}

static void read_enum_mbrs(KlcFile *klc, Vector *vec)
{
    uint16_t member_count = 0;
    read_uint16(klc, &member_count);

    for (uint16_t j = 0; j < member_count; j++) {
        KlcEnumValue *member = malloc(sizeof(*member));
        vector_push_back(vec, &member);
        uint16_t name_index = 0;
        read_uint16(klc, &name_index);
        uint64_t value = 0;
        read_uint64(klc, &value);
        member->name_index = name_index;
        member->value = (int64_t)value;
    }
}

static void read_enums(KlcFile *klc, Vector *vec)
{
    uint16_t size = 0;
    read_uint16(klc, &size);

    for (uint16_t i = 0; i < size; i++) {
        KlcEnum *enm = malloc(sizeof(*enm));
        vector_push_back(vec, &enm);
        read_uint16(klc, &enm->name_index);
        vector_init_ptr(&enm->mbrs);
        read_enum_mbrs(klc, &enm->mbrs);
    }
}

static void skip_enums(KlcFile *klc)
{
    uint16_t size = 0;
    read_uint16(klc, &size);
    for (uint16_t i = 0; i < size; i++) {
        uint16_t name_index, member_count;
        read_uint16(klc, &name_index);
        read_uint16(klc, &member_count);
        for (uint16_t j = 0; j < member_count; j++) {
            uint16_t member_name;
            uint64_t value;
            read_uint16(klc, &member_name);
            read_uint64(klc, &value);
        }
    }
}

KlcFile *read_klc_file(char *path, int rt)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return NULL;

    KlcFile *klc = malloc(sizeof(*klc));
    klc->path = path;
    klc->filp = fp;
    hashmap_init(&klc->map, __item_entry_equal);
    void *empty = NULL;
    for (int i = 0; i < ITEM_MAX; i++) {
        if (i == ITEM_LINK) continue;
        vector_init_ptr(klc->objs + i);
        vector_push_back(klc->objs + i, &empty);
    }

    uint16_t empty_index = 0;
    Vector *links = klc->objs + ITEM_LINK;
    vector_init(links, sizeof(uint16_t));
    vector_push_back(links, &empty_index);

    read_bytes(klc, klc->magic, 4);
    read_uint32(klc, &klc->version);
    read_uint16(klc, &klc->num_rt_consts);
    read_uint16(klc, &klc->pkg_path_index);
    read_uint8(klc, &klc->endian);
    read_uint8(klc, &klc->padding[0]);
    read_uint8(klc, &klc->padding[1]);
    read_uint8(klc, &klc->padding[2]);

    if (check_header(klc)) {
        fclose(fp);
        free_klc_file(klc);
        return NULL;
    }

    read_consts(klc, klc->objs + ITEM_RT_CONST);
    read_imports(klc, klc->objs + ITEM_IMPORT);
    read_links(klc, klc->objs + ITEM_LINK);
    read_codes(klc, klc->objs + ITEM_CODE);
    read_bytecodes(klc, klc->objs + ITEM_BYTECODE);

    if (1) {
        read_consts(klc, klc->objs + ITEM_CONST);
        read_vars(klc, klc->objs + ITEM_VAR);
        read_vars(klc, klc->objs + ITEM_CONST_VAR);
        read_funcs(klc, klc->objs + ITEM_FUNC);
        read_classes(klc, klc->objs + ITEM_CLASS);
        read_lineinfos(klc, klc->objs + ITEM_LINEINFO);
        if (rt) {
            skip_enums(klc);
        } else {
            read_enums(klc, klc->objs + ITEM_ENUM);
        }
        read_inline_sites(klc, klc->objs + ITEM_INLINE_SITE);
        read_inline_pcs(klc, klc->objs + ITEM_INLINE_PC);
        read_local_names(klc, klc->objs + ITEM_LOCAL_NAME);
    }

    KlcConst *k = klc_get_const(klc, klc->pkg_path_index);
    ASSERT(k && (k->type == KLC_CONST_SHORT_ASCII || k->type == KLC_CONST_ASCII));
    klc->pkg_path = k->sval;

    fclose(fp);

    return klc;
}

void init_klc_file(KlcFile *klc, char *path, char *pkg_path)
{
    memcpy(klc->magic, "klc", 4);
    klc->version = KOALA_VERSION;
    klc->num_rt_consts = 0;
    klc->pkg_path_index = 0;
    klc->endian = 0;
    klc->padding[0] = 0;
    klc->padding[1] = 0;
    klc->padding[2] = 0;
    klc->path = path;
    klc->pkg_path = atom(pkg_path);
    klc->filp = NULL;

    hashmap_init(&klc->map, __item_entry_equal);

    void *empty = NULL;
    for (int i = 0; i < ITEM_MAX; i++) {
        if (i == ITEM_LINK) continue;
        vector_init_ptr(klc->objs + i);
        vector_push_back(klc->objs + i, &empty);
    }

    uint16_t empty_index = 0;
    Vector *links = klc->objs + ITEM_LINK;
    vector_init(links, sizeof(uint16_t));
    vector_push_back(links, &empty_index);

    klc->pkg_path_index = klc_add_str(klc, pkg_path, strlen(pkg_path));
}

static void fini_consts(Vector *vec)
{
    KlcConst *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        switch (item->type) {
            case KLC_CONST_BYTES:
                free(item->sval);
                break;
            case KLC_CONST_SHORT_TUPLE:
            case KLC_CONST_SHORT_LIST:
            case KLC_CONST_TUPLE:
            case KLC_CONST_LIST:
            case KLC_CONST_DICT:
            case KLC_CONST_RANGE:
            case KLC_CONST_SLICE:
                /* elements are other consts in this pool, freed by this loop */
                vector_destroy(item->val);
                break;
            default:
                break;
        }
        free(item);
    }

    vector_fini(vec);
}

static void fini_vars(Vector *vec)
{
    KlcVar *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        free(item);
    }

    vector_fini(vec);
}

static void fini_anns(Vector *vec)
{
    KlcAnnot *ann;
    vector_foreach(ann, vec) {
        if (!ann) continue;

        /*
         * read_anns mallocs each param and the params vector buffer;
         * free both before the annotation itself.
         */
        KlcAnnotParam *param;
        vector_foreach(param, &ann->params) {
            if (!param) continue;
            free(param);
        }
        vector_fini(&ann->params);

        free(ann);
    }
    vector_fini(vec);
}

static void fini_func(KlcFunc *fn)
{
    KlcArgument *arg;
    vector_foreach(arg, &fn->args) {
        if (!arg) continue;
        free(arg);
    }
    vector_fini(&fn->args);

    KlcTypeParam *tp;
    vector_foreach(tp, &fn->tps) {
        if (!tp) continue;
        vector_fini(&tp->bounds);
        free(tp);
    }
    vector_fini(&fn->tps);

    fini_anns(&fn->anns);

    free(fn);
}

static void fini_funcs(Vector *vec)
{
    KlcFunc *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        fini_func(item);
    }

    vector_fini(vec);
}

static void fini_klass(KlcKlass *kls)
{
    KlcTypeParam *tp;
    vector_foreach(tp, &kls->tps) {
        if (!tp) continue;
        vector_fini(&tp->bounds);
        free(tp);
    }
    vector_fini(&kls->tps);

    fini_anns(&kls->anns);

    vector_fini(&kls->bases);
    vector_fini(&kls->pip);
    vector_fini(&kls->lro);

    KlcIntfEntry *intf;
    vector_foreach(intf, &kls->intf_table) {
        if (!intf) continue;
        vector_fini(&intf->methods);
        vector_fini(&intf->parents);
        free(intf);
    }
    vector_fini(&kls->intf_table);

    KlcVar *field;
    vector_foreach(field, &kls->fields) {
        if (!field) continue;
        free(field);
    }
    vector_fini(&kls->fields);

    KlcFunc *method;
    vector_foreach(method, &kls->methods) {
        if (!method) continue;
        fini_func(method);
    }
    vector_fini(&kls->methods);

    free(kls);
}

static void fini_klasses(Vector *vec)
{
    KlcKlass *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        fini_klass(item);
    }

    vector_fini(vec);
}

static void fini_imports(Vector *vec)
{
    KlcImport *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        free(item);
    }

    vector_fini(vec);
}

static inline void fini_links(Vector *vec) { vector_fini(vec); }

static void fini_codes(Vector *vec)
{
    KlcCode *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        free(item);
    }

    vector_fini(vec);
}

static void fini_bytecodes(Vector *vec)
{
    KlcByteCode *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        free(item->codes);
        free(item);
    }

    vector_fini(vec);
}

/* free a vector of malloc'd plain items (lineinfo, inline site/pc, local name) */
static void fini_ptr_items(Vector *vec)
{
    void *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        free(item);
    }

    vector_fini(vec);
}

static void fini_enums(Vector *vec)
{
    KlcEnum *enm;
    vector_foreach(enm, vec) {
        if (!enm) continue;
        KlcEnumValue *member;
        vector_foreach(member, &enm->mbrs) {
            if (member) free(member);
        }
        vector_fini(&enm->mbrs);
        free(enm);
    }
    vector_fini(vec);
}

void fini_klc_file(KlcFile *klc)
{
    hashmap_fini(&klc->map, __item_entry_free, NULL);

    fini_consts(klc->objs + ITEM_RT_CONST);
    fini_imports(klc->objs + ITEM_IMPORT);
    fini_links(klc->objs + ITEM_LINK);
    fini_codes(klc->objs + ITEM_CODE);
    fini_bytecodes(klc->objs + ITEM_BYTECODE);

    fini_consts(klc->objs + ITEM_CONST);
    fini_vars(klc->objs + ITEM_VAR);
    fini_vars(klc->objs + ITEM_CONST_VAR);
    fini_funcs(klc->objs + ITEM_FUNC);
    fini_klasses(klc->objs + ITEM_CLASS);
    fini_ptr_items(klc->objs + ITEM_LINEINFO);
    fini_enums(klc->objs + ITEM_ENUM);
    fini_ptr_items(klc->objs + ITEM_INLINE_SITE);
    fini_ptr_items(klc->objs + ITEM_INLINE_PC);
    fini_ptr_items(klc->objs + ITEM_LOCAL_NAME);
}

void free_klc_file(KlcFile *klc)
{
    fini_klc_file(klc);
    free(klc);
}

KlcConst *klc_get_const(KlcFile *klc, uint16_t index)
{
    Vector *consts = klc->objs + ITEM_CONST;
    KlcConst *k = vector_get(consts, index);
    return k;
}

KlcConst *klc_get_rt_const(KlcFile *klc, uint16_t index)
{
    Vector *consts = klc->objs + ITEM_RT_CONST;
    KlcConst *k = vector_get(consts, index);
    return k;
}

char *klc_get_str(KlcFile *klc, uint16_t index)
{
    KlcConst *k = klc_get_const(klc, index);
    return k ? k->sval : NULL;
}

char *klc_get_rt_str(KlcFile *klc, uint16_t index)
{
    KlcConst *k = klc_get_rt_const(klc, index);
    return k ? k->sval : NULL;
}

uint32_t klc_get_bytecodes(KlcFile *klc, uint8_t **codes)
{
    Vector *vec = klc->objs + ITEM_BYTECODE;
    KlcByteCode *item;
    vector_foreach(item, vec) {
        if (!item) continue;
        uint8_t *data = malloc(item->size);
        memcpy(data, item->codes, item->size);
        *codes = data;
        return item->size;
    }
    return 0;
}

void klc_add_lineinfo(KlcFile *klc, uint32_t pc, uint32_t line, uint16_t col, char *filename)
{
    ASSERT(filename);
    Vector *vec = klc->objs + ITEM_LINEINFO;
    uint16_t name_index = klc_add_str(klc, filename, strlen(filename));
    KlcLineInfo *info = malloc(sizeof(*info));
    info->pc = pc;
    info->line = line;
    info->col = col;
    info->name_index = name_index;
    vector_push_back(vec, &info);
}

uint32_t klc_add_inline_site(KlcFile *klc, char *func_name, char *filename, uint32_t line,
                             uint32_t parent)
{
    Vector *vec = klc->objs + ITEM_INLINE_SITE;
    KlcInlineSite *site = malloc(sizeof(*site));
    site->func_index = klc_add_str(klc, func_name, strlen(func_name));
    site->file_index = filename ? klc_add_str(klc, filename, strlen(filename)) : 0;
    site->line = line;
    site->parent = parent;
    vector_push_back(vec, &site);
    return vector_size(vec) - 1;
}

void klc_add_inline_pc(KlcFile *klc, uint32_t pc, uint32_t site)
{
    KlcInlinePc *item = malloc(sizeof(*item));
    item->pc = pc;
    item->site = site;
    vector_push_back(klc->objs + ITEM_INLINE_PC, &item);
}

void klc_add_local_name(KlcFile *klc, uint16_t code_index, char *name, uint16_t slot)
{
    ASSERT(name);
    KlcLocalName *item = malloc(sizeof(*item));
    item->code_index = code_index;
    item->name_index = klc_add_str(klc, name, strlen(name));
    item->slot = slot;
    vector_push_back(klc->objs + ITEM_LOCAL_NAME, &item);
}

#ifdef __cplusplus
}
#endif
