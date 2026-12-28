/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "klc.h"
#include "log.h"
#include "mm.h"
#include "parser.h"
#include "str.h"
#include "symbol.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FIXUP_UNKNOWN,
    FIXUP_TP_BOUND,
    FIXUP_TP_DEFAULT,
    FIXUP_FUNC_PARAM,
    FIXUP_FUNC_RET,
    FIXUP_KLASS_BASE,
    FIXUP_FUNC_PROTO,
    FIXUP_VAR_TYPE,
} FixupKind;

typedef struct _FixupEntry {
    FixupKind kind;
    void *owner;
    int index;
    /* The function or class whose type parameters the fixed type may use,
       or NULL. A method is not a top-level symbol of the package, so the
       owner of its type parameter cannot be found by name. */
    Symbol *scope;
} FixupEntry;

typedef struct _LoadKlcContext {
    ParserModule *pm;
    HashMap *stbl;
    PkgSymbol *pkg_sym;
    KlcFile *klc;
    void *owner;
    /* The scope of the fixup being done, see FixupEntry.scope. */
    Symbol *scope;
    char *path;
    int is_builtin;
    Vector fixups;
    Vector stage_2_fixups;
} LoadContext;

static inline int ts_need_fixup(TypeSpec *ts)
{
    ASSERT(ts);
    // if (!ts) return 0;

    if (ts->kind == TYPE_OPTIONAL) return ts_need_fixup(ts->opt.src);

    if (ts->kind == TYPE_VA_LIST) return ts_need_fixup(ts->va_list.src);

    if (ts->kind == TYPE_PROTO) {
        TypeSpec *arg;
        vector_foreach(arg, ts->proto_type.args) {
            if (ts_need_fixup(arg)) return 1;
        }
        return ts_need_fixup(ts->proto_type.ret);
    }

    if (ts->kind == TYPE_ENUM) {
        return ts->sym_id < 0;
    }

    return ts->kind == TYPE_GENERIC_REF || ts->kind == TYPE_GENERIC_VAR ||
           ts->kind == TYPE_MANGLED || ts->kind == TYPE_KLASS || ts->kind == TYPE_UNION;
}

static void add_fixup_entry(FixupEntry *entry, TypeSpec *ts, LoadContext *ctx)
{
    ASSERT(ts_need_fixup(ts));

    vector_push_back(&ctx->fixups, entry);
}

static void add_stage_2_fixup_entry(FixupEntry *entry, LoadContext *ctx)
{
    vector_push_back(&ctx->stage_2_fixups, entry);
}

/* Type specs of global variables and class fields live on the symbol itself;
 * register a fixup for them so cross-package class types are resolved at
 * module load time, instead of keeping sym_id == -1 forever. */
static void add_var_fixup_entry(Symbol *var_sym, TypeSpec *ts, LoadContext *ctx)
{
    if (!ts_need_fixup(ts)) return;

    FixupEntry entry = {
        .kind = FIXUP_VAR_TYPE,
        .owner = var_sym,
        .index = -1,
    };

    if (ts->kind == TYPE_MANGLED) {
        add_stage_2_fixup_entry(&entry, ctx);
    } else {
        add_fixup_entry(&entry, ts, ctx);
    }
}

static Symbol *_get_symbol(char *pkg, char *name, LoadContext *ctx)
{
    HashMap *stbl = ctx->stbl;
    if (pkg) {
        Symbol *pkg_sym = stbl_get(ctx->pm->imported, pkg);
        if (!pkg_sym) {
            PkgSymbol *_sym = import_package(ctx->pm, pkg);
            if (!_sym) {
                fprintf(stderr, "failed to import package: %s", pkg);
                return NULL;
            }
            pkg_sym = (Symbol *)_sym;
        }
        stbl = pkg_sym->stbl;
    }
    return stbl_get(stbl, name);
}

static void update_type_sym_id(TypeSpec *ts, LoadContext *ctx)
{
    if (ts->kind == TYPE_MANGLED) {
        Symbol *sym = _get_symbol(ts->mangled.path, ts->mangled.name, ctx);
        if (sym) {
            log_info("found symbol for mangled type: %s", ts->mangled.name);
            ts->sym_id = sym->id;
        } else {
            UNREACHABLE();
        }

        if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
            KlassSymbol *kls_sym = (KlassSymbol *)sym;
            TypeSpec *_ts;
            vector_foreach(_ts, &kls_sym->bases) {
                update_type_sym_id(_ts, ctx);
            }
        }
    }
}

static void fixup_type_spec(TypeSpec **ts_ptr, LoadContext *ctx)
{
    ASSERT(ts_ptr);
    TypeSpec *ts = *ts_ptr;
    ASSERT(ts);

    if (ts->kind == TYPE_GENERIC_REF) {
        Symbol *sym = _get_symbol(ts->generic_ref.pkg, ts->generic_ref.name, ctx);
        if (sym) {
            log_info("found symbol for generic_ref type: %s", ts->generic_ref.name);
            ts->sym_id = sym->id;
        } else {
            UNREACHABLE();
        }
        TypeSpec **arg;
        vector_foreach_ptr(arg, ts->generic_ref.args) {
            if (ts_need_fixup(*arg)) fixup_type_spec(arg, ctx);
        }
    } else if (ts->kind == TYPE_GENERIC_VAR) {
        // Try the scope first: the owner may be a method, and a top-level
        // symbol of the same name is then a different symbol.
        Symbol *owner = NULL;
        Symbol *scope = ctx->scope;
        if (scope && !strcmp(scope->name, ts->generic_var.owner)) owner = scope;
        if (!owner) owner = stbl_get(ctx->stbl, ts->generic_var.owner);
        if (!owner) {
            Symbol *sym = ctx->owner;
            ASSERT(sym && sym->kind == SYM_FUNC);
            ASSERT(!strcmp(sym->name, ts->generic_var.owner));
            owner = sym;
        }
        ASSERT(owner);
        Symbol *tp_sym = stbl_get(owner->stbl, ts->generic_var.name);
        ASSERT(tp_sym && tp_sym->kind == SYM_TYPE_PARAM);
        ts->sym_id = tp_sym->id;
        ts->generic_var.index = ((TypeParamSymbol *)tp_sym)->index;
        ASSERT(ts->generic_var.index >= 0);
    } else if (ts->kind == TYPE_ENUM) {
        Symbol *sym = _get_symbol(ts->enum_type.pkg, ts->enum_type.name, ctx);
        ASSERT(sym && sym->kind == SYM_ENUM);
        ts->sym_id = sym->id;
    } else if (ts->kind == TYPE_KLASS) {
        Symbol *sym = _get_symbol(ts->klass_type.pkg, ts->klass_type.name, ctx);
        if (sym) {
            log_info("found symbol for klass type: %s", ts->klass_type.name);
            ts->sym_id = sym->id;
        } else {
            // TODO:
            // ASSERT(ts->sym_id >= 0);
        }
    } else if (ts->kind == TYPE_MANGLED) {
        Symbol *origin = _get_symbol(ts->mangled.path, ts->mangled.name, ctx);
        ASSERT(origin && (origin->kind == SYM_CLASS || origin->kind == SYM_TRAIT));
        log_info("found origin symbol for mangled type: %s", ts->mangled.name);
        TypeSpec **arg;
        vector_foreach_ptr(arg, ts->mangled.args) {
            if (ts_need_fixup(*arg)) {
                log_info("fixup type spec for mangled arg-%d", i__);
                fixup_type_spec(arg, ctx);
            }
        }
        update_type_sym_id(ts, ctx);
        InstanceSymbol *inst_sym =
            find_or_add_instance(ctx->stbl, origin, ts->mangled.args, ctx->pm);
        ASSERT(inst_sym);
        type_spec_free(ts);
        *ts_ptr = inst_sym->instance_ts;
    } else if (ts->kind == TYPE_UNION) {
        TypeSpec **arg;
        vector_foreach_ptr(arg, ts->union_type.args) {
            if (ts_need_fixup(*arg)) {
                log_info("fixup type spec for union arg-%d", i__);
                fixup_type_spec(arg, ctx);
            }
        }
    } else if (ts->kind == TYPE_OPTIONAL) {
        if (ts_need_fixup(ts->opt.src)) {
            TypeSpec **_src_ts = &ts->opt.src;
            fixup_type_spec(_src_ts, ctx);
        }
    } else if (ts->kind == TYPE_VA_LIST) {
        if (ts_need_fixup(ts->va_list.src)) fixup_type_spec(&ts->va_list.src, ctx);
    } else if (ts->kind == TYPE_PROTO) {
        TypeSpec **arg;
        vector_foreach_ptr(arg, ts->proto_type.args) {
            if (ts_need_fixup(*arg)) fixup_type_spec(arg, ctx);
        }
        if (ts_need_fixup(ts->proto_type.ret)) fixup_type_spec(&ts->proto_type.ret, ctx);
    } else {
        UNREACHABLE();
    }
}

static void __do_fixup(Vector *fixups, LoadContext *ctx)
{
    FixupEntry *entry;
    vector_foreach_ptr(entry, fixups) {
        if (!entry) continue;
        ctx->owner = entry->owner;
        ctx->scope = entry->scope;
        switch (entry->kind) {
            case FIXUP_TP_BOUND: {
                TypeParamSymbol *tp = (TypeParamSymbol *)entry->owner;
                TypeSpec **ts_ptr = vector_get_ptr(&tp->bound, entry->index);
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            case FIXUP_TP_DEFAULT: {
                TypeParamSymbol *tp = (TypeParamSymbol *)entry->owner;
                TypeSpec **ts_ptr = &tp->dfl_ts;
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            case FIXUP_FUNC_PARAM: {
                ArgInfo *arg = entry->owner;
                TypeSpec **ts_ptr = &arg->ts;
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            case FIXUP_FUNC_RET: {
                FuncSymbol *fn_sym = entry->owner;
                TypeSpec **ts_ptr = &fn_sym->ret;
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            case FIXUP_KLASS_BASE: {
                KlassSymbol *kls_sym = entry->owner;
                TypeSpec **ts_ptr = vector_get_ptr(&kls_sym->bases, entry->index);
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            case FIXUP_FUNC_PROTO: {
                FuncSymbol *fn_sym = entry->owner;
                // create proto type for this function
                ASSERT(fn_sym->ts == NULL);
                fn_sym->ts = func_type_spec_from_arginfo(fn_sym->params, fn_sym->ret);
                log_info("created proto type for function '%s'", fn_sym->name);
                log_type_spec(fn_sym->ts);
                break;
            }
            case FIXUP_VAR_TYPE: {
                Symbol *var_sym = entry->owner;
                TypeSpec **ts_ptr = &var_sym->ts;
                fixup_type_spec(ts_ptr, ctx);
                break;
            }
            default: {
                UNREACHABLE();
                break;
            }
        }
    }
}

static void do_fixup(LoadContext *ctx)
{
    __do_fixup(&ctx->fixups, ctx);
    __do_fixup(&ctx->stage_2_fixups, ctx);
}

static void load_type_params(Vector *tps, Vector *result, Symbol *owner, LoadContext *ctx)
{
    KlcTypeParam *tp;
    vector_foreach(tp, tps) {
        if (!tp) continue;

        KlcConst *name = klc_get_const(ctx->klc, tp->name_index);
        TypeParamSymbol *tp_sym = stbl_add_type_param(owner->stbl, name->sval, owner);
        tp_sym->index = vector_size(result);
        tp_sym->which = tp->which;
        vector_push_back(result, &tp_sym);

        // add bounds
        uint16_t bound;
        vector_foreach(bound, &tp->bounds) {
            if (!bound) continue;
            KlcConst *bound_k = klc_get_const(ctx->klc, bound);
            TypeSpec *ts = type_spec_from_str(bound_k->sval);
            vector_push_back(&tp_sym->bound, &ts);
            if (ts->kind == TYPE_GENERIC_REF) {
                log_info("generic_ref type in type param bound: %s", ts->signature);
                FixupEntry entry = {
                    .kind = FIXUP_TP_BOUND,
                    .owner = (Symbol *)tp_sym,
                    .index = vector_size(&tp_sym->bound) - 1,
                    .scope = owner,
                };
                add_fixup_entry(&entry, ts, ctx);
            } else if (ts->kind == TYPE_MANGLED) {
                UNREACHABLE();
            }
        }

        // add the default type (dfl_index 0 = none); a closed default may still
        // need fixup (e.g. list[float32] or a concrete generic instance)
        if (tp->dfl_index) {
            KlcConst *dfl_k = klc_get_const(ctx->klc, tp->dfl_index);
            TypeSpec *dfl = type_spec_from_str(dfl_k->sval);
            tp_sym->dfl_ts = dfl;
            if (ts_need_fixup(dfl)) {
                FixupEntry entry = {
                    .kind = FIXUP_TP_DEFAULT,
                    .owner = (Symbol *)tp_sym,
                    .index = 0,
                    .scope = owner,
                };
                add_fixup_entry(&entry, dfl, ctx);
            }
        }
    }
}

/* `ts` is the declared type: a bool is stored as an int in klc, so a bool-typed
   constant (e.g. the default of `flag = true`) is turned back into LIT_BOOL */
static Literal *klc_const_to_literal(KlcConst *k, TypeSpec *ts)
{
    Literal *lit = mm_alloc_obj(lit);

    switch (k->type) {
        case KLC_CONST_NONE: {
            lit->which = LIT_NONE;
            break;
        }
        case KLC_CONST_INT: {
            if (type_is_bool(ts)) {
                lit->which = LIT_BOOL;
                lit->bval = k->ival ? 1 : 0;
                break;
            }
            lit->which = LIT_INT;
            lit->sign = k->sign;
            lit->len = k->len;
            lit->ival = k->ival;
            break;
        }
        case KLC_CONST_BF16: {
            /* bf16 is 2 bytes wide as f16, its own kind keeps them apart */
            lit->which = LIT_BFLT16;
            lit->len = 2;
            lit->fval = k->fval;
            break;
        }
        case KLC_CONST_FLT: {
            lit->which = LIT_FLT;
            lit->len = k->len;
            lit->fval = k->fval;
            break;
        }
        case KLC_CONST_SHORT_ASCII:
        case KLC_CONST_SHORT_UTF8:
        case KLC_CONST_ASCII:
        case KLC_CONST_UTF8: {
            lit->which = LIT_STR;
            lit->len = k->len;
            /* klc string constants are atoms, freed by fini_atom() */
            lit->sval = k->sval;
            break;
        }
        case KLC_CONST_BYTES: {
            lit->which = LIT_BYTES;
            lit->len = k->len;
            lit->sval = str_ndup(k->sval, k->len);
            break;
        }
        default: {
            NYI();
            break;
        }
    }

    return lit;
}

static int to_symbol_flags(uint16_t klc_flags)
{
    int flags = SYM_FLAGS_EXT;
    if (klc_flags & KLC_FLAGS_PUB) flags |= SYM_FLAGS_PUBLIC;
    if (klc_flags & KLC_FLAGS_MUT) flags |= SYM_FLAGS_MUTABLE;
    if (klc_flags & KLC_FLAGS_CONST) flags |= SYM_FLAGS_CONST;
    if (klc_flags & KLC_FLAGS_STATIC) flags |= SYM_FLAGS_STATIC;
    return flags;
}

static void load_func(KlcFunc *fn, KlassSymbol *kls_sym, LoadContext *ctx)
{
    Vector *params = vector_create_ptr();

    KlcArgument *arg;
    vector_foreach(arg, &fn->args) {
        if (!arg) continue;
        ArgInfo *arg_info = mm_alloc_obj(arg_info);
        KlcConst *name = klc_get_const(ctx->klc, arg->name_index);
        KlcConst *ty_k = klc_get_const(ctx->klc, arg->type_index);
        TypeSpec *ts = type_spec_from_str(ty_k->sval);
        KlcConst *def_val = klc_get_const(ctx->klc, arg->const_index);
        arg_info->name = name->sval;
        arg_info->ts = ts;
        arg_info->has_dfl_val = def_val ? 1 : 0;
        arg_info->dfl_val = def_val ? klc_const_to_literal(def_val, ts) : NULL;
        vector_push_back(params, &arg_info);
    }

    KlcConst *k = klc_get_const(ctx->klc, fn->name_index);
    KlcConst *ret = klc_get_const(ctx->klc, fn->ret_type_index);
    TypeSpec *ret_ts = ret ? type_spec_from_str(ret->sval) : no_type_spec();

    HashMap *stbl = kls_sym ? kls_sym->stbl : ctx->stbl;
    int flags = to_symbol_flags(fn->flags);
    log_info("loading function '%s' with flags: 0x%x\n", k->sval, flags);
    Symbol *sym = stbl_add_func(stbl, k->sval, ret_ts, params, flags);
    ASSERT(sym);
    sym->parent = kls_sym;
    // both funcs and methods belong to this package
    sym->path = ctx->path;
    if (!kls_sym) {
        sym->parent = ctx->pkg_sym;
    }

    /* rebuild the '@noesc' escape summary from the serialized annotation so an
       imported native keeps its noescape params (see write_meta_func) */
    FuncSymbol *fn_sym = (FuncSymbol *)sym;
    KlcAnnot *ann;
    vector_foreach(ann, &fn->anns) {
        if (!ann) continue;
        KlcConst *ann_name = klc_get_const(ctx->klc, ann->name_index);
        if (!ann_name || !str_equal(ann_name->sval, "noesc")) continue;

        Vector *names = vector_create_ptr();
        KlcAnnotParam *ap;
        vector_foreach(ap, &ann->params) {
            if (!ap || ap->which != ANNOT_PARAM_ID) continue;
            KlcConst *pn = klc_get_const(ctx->klc, ap->key_index);
            if (pn) vector_push_back(names, &pn->sval);
        }

        if (!vector_empty(names)) {
            fn_sym->noesc_params = names;
        } else {
            vector_destroy(names);
        }
    }

    // The param fixups need the function symbol as their scope.
    ArgInfo *param;
    vector_foreach(param, params) {
        if (!param) continue;
        TypeSpec *ts = param->ts;
        if (!ts_need_fixup(ts)) continue;
        FixupEntry entry = {
            .kind = FIXUP_FUNC_PARAM,
            .owner = param,
            .index = -1,
            .scope = sym,
        };
        if (ts->kind == TYPE_MANGLED) {
            add_stage_2_fixup_entry(&entry, ctx);
        } else {
            add_fixup_entry(&entry, ts, ctx);
        }
    }

    load_type_params(&fn->tps, &((FuncSymbol *)sym)->tps, sym, ctx);

    if (ts_need_fixup(ret_ts)) {
        FixupEntry entry = {
            .kind = FIXUP_FUNC_RET,
            .owner = sym,
            .index = -1,
            .scope = sym,
        };
        if (ret_ts->kind == TYPE_MANGLED) {
            add_stage_2_fixup_entry(&entry, ctx);
        } else {
            add_fixup_entry(&entry, ret_ts, ctx);
        }
    } else {
        // nothing
    }

    // after all params and ret type are fixed, we can create proto type for this function
    FixupEntry proto_entry = {
        .kind = FIXUP_FUNC_PROTO,
        .owner = sym,
        .index = -1,
    };
    add_stage_2_fixup_entry(&proto_entry, ctx);

    if (kls_sym) {
        vector_push_back(kls_sym->funcs, &sym);
    }

    log_info("loaded function '%s' for class '%s'", sym->name,
             kls_sym ? kls_sym->name : "<module>");

    sym->status = SYM_RESOLVED;
}

static void load_bases(KlcKlass *kls, KlassSymbol *sym, LoadContext *ctx)
{
    uint16_t base;
    vector_foreach(base, &kls->bases) {
        if (!base) continue;
        KlcConst *base_k = klc_get_const(ctx->klc, base);
        TypeSpec *ts = type_spec_from_str(base_k->sval);
        vector_push_back(&sym->bases, &ts);
        if (ts->kind == TYPE_GENERIC_REF || ts->kind == TYPE_KLASS) {
            log_info("generic_ref type in klass base: %s", ts->signature);
            FixupEntry entry = {
                .kind = FIXUP_KLASS_BASE,
                .owner = sym,
                .index = vector_size(&sym->bases) - 1,
            };
            add_fixup_entry(&entry, ts, ctx);
        } else if (ts->kind == TYPE_MANGLED) {
            log_info("mangled type in klass base: %s", ts->signature);
            FixupEntry entry = {
                .kind = FIXUP_KLASS_BASE,
                .owner = sym,
                .index = vector_size(&sym->bases) - 1,
            };
            add_stage_2_fixup_entry(&entry, ctx);
        } else {
            UNREACHABLE();
        }
    }
}

static int __type_in_vec(Vector *vec, TypeSpec *ts)
{
    TypeSpec *existing_ts;
    vector_foreach(existing_ts, vec) {
        if (!existing_ts) continue;
        if (existing_ts == ts) {
            return 1;
        }
    }
    return 0;
}

#ifndef NOLOG
void print_vtbl_info(KlassSymbol *sym);
#endif

static void load_pip_lro_scm(KlcKlass *kls, KlassSymbol *sym, LoadContext *ctx)
{
    uint16_t pip;
    vector_foreach(pip, &kls->pip) {
        if (!pip) continue;
        KlcConst *base_k = klc_get_const(ctx->klc, pip);
        TypeSpec *ts = type_spec_from_str(base_k->sval);
        vector_push_back(&sym->pip, &ts);
    }

    uint16_t lro;
    vector_foreach(lro, &kls->lro) {
        if (!lro) continue;
        KlcConst *base_k = klc_get_const(ctx->klc, lro);
        TypeSpec *ts = type_spec_from_str(base_k->sval);
        vector_push_back(&sym->lro, &ts);
    }

    TypeSpec *ts;
    vector_foreach(ts, &sym->lro) {
        if (!ts) continue;

        if (!__type_in_vec(&sym->pip, ts)) {
            vector_push_back(&sym->scm, &ts);
        }
    }

#ifndef NOLOG
    print_vtbl_info(sym);
#endif
}

static void load_field(KlcVar *field, int index, KlassSymbol *kls_sym, LoadContext *ctx)
{
    KlcConst *name = klc_get_const(ctx->klc, field->name_index);
    KlcConst *ty_k = klc_get_const(ctx->klc, field->type_index);
    TypeSpec *ts = type_spec_from_str(ty_k->sval);
    int flags = to_symbol_flags(field->flags);
    Symbol *sym = stbl_add_var(kls_sym->stbl, name->sval, ts, flags);
    sym->parent = kls_sym;
    sym->status = SYM_RESOLVED;
    ((VarSymbol *)sym)->index = index;
    vector_push_back(kls_sym->fields, &sym);
    add_var_fixup_entry(sym, ts, ctx);
}

static void load_klass(KlcKlass *kls, LoadContext *ctx)
{
    KlcConst *k = klc_get_const(ctx->klc, kls->name_index);

    KlassSymbol *cls_sym;
    int flags = to_symbol_flags(kls->flags);
    if (kls->flags & KLC_FLAGS_TRAIT) {
        cls_sym = stbl_add_klass(ctx->stbl, k->sval, flags, 1);
    } else {
        cls_sym = stbl_add_klass(ctx->stbl, k->sval, flags, 0);
    }
    cls_sym->path = ctx->path;
    cls_sym->parent = ctx->pkg_sym;
    TypeSpec *instance_ts = klass_type_spec(ctx->path, k->sval);
    cls_sym->instance_ts = instance_ts;
    instance_ts->sym_id = cls_sym->id;
    cls_sym->ts = type_type_spec();

    // add type params
    load_type_params(&kls->tps, &cls_sym->tps, (Symbol *)cls_sym, ctx);

    // add bases
    load_bases(kls, cls_sym, ctx);

    // add pip & lro & scm
    load_pip_lro_scm(kls, cls_sym, ctx);

    // add fields
    KlcVar *field;
    vector_foreach(field, &kls->fields) {
        if (!field) continue;
        if (!(field->flags & KLC_FLAGS_PUB)) {
            continue;
        }
        // slot 0 is an empty placeholder, same index as the runtime loader
        load_field(field, i__ - 1, cls_sym, ctx);
    }

    // add methods
    KlcFunc *fn;
    vector_foreach(fn, &kls->methods) {
        if (!fn) continue;
        // TODO:
        if (!(fn->flags & KLC_FLAGS_PUB)) {
            KlcConst *kc = klc_get_const(ctx->klc, fn->name_index);
            log_info("skipping non-public method: %s", kc->sval);
            continue;
        }
        load_func(fn, cls_sym, ctx);
    }

    cls_sym->status = SYM_RESOLVED;
}

static void load_funcs(LoadContext *ctx)
{
    KlcFile *klc = ctx->klc;

    KlcFunc *item;
    vector_foreach(item, klc->objs + ITEM_FUNC) {
        if (!item) continue;
        if (!(item->flags & KLC_FLAGS_PUB)) {
            continue;
        }
        load_func(item, NULL, ctx);
    }
}

static void load_enums(LoadContext *ctx)
{
    KlcEnum *enm;
    vector_foreach(enm, ctx->klc->objs + ITEM_ENUM) {
        if (!enm) continue;

        KlcConst *name = klc_get_const(ctx->klc, enm->name_index);
        EnumSymbol *sym = stbl_add_enum(ctx->stbl, name->sval, SYM_FLAGS_EXT | SYM_FLAGS_PUBLIC);
        ASSERT(sym);
        sym->path = ctx->path;
        sym->parent = ctx->pkg_sym;
        sym->status = SYM_RESOLVED;
        sym->ts = enum_type_spec(ctx->path, name->sval);
        sym->ts->sym_id = sym->id;

        KlcEnumValue *value;
        vector_foreach(value, &enm->mbrs) {
            if (!value) continue;
            KlcConst *member_name = klc_get_const(ctx->klc, value->name_index);
            EnumMemberSym member = { member_name->sval, value->value };
            vector_push_back(&sym->members, &member);
        }

        /* the root traits are implied by the enum, so they are not in the .klc file */
        enum_add_root_bases(sym, ctx->stbl, ctx->pm);
    }
}

static void load_klasses(LoadContext *ctx)
{
    KlcFile *klc = ctx->klc;

    KlcKlass *kls;
    vector_foreach(kls, klc->objs + ITEM_CLASS) {
        if (!kls) continue;
        if (!(kls->flags & KLC_FLAGS_PUB)) {
            continue;
        }

        load_klass(kls, ctx);
    }
}

static void load_globals(LoadContext *ctx)
{
    KlcFile *klc = ctx->klc;

    KlcVar *item;
    vector_foreach(item, klc->objs + ITEM_VAR) {
        if (!item) continue;
        if (!(item->flags & KLC_FLAGS_PUB)) {
            continue;
        }

        KlcConst *k = klc_get_const(ctx->klc, item->name_index);
        KlcConst *ty_k = klc_get_const(ctx->klc, item->type_index);
        TypeSpec *ts = type_spec_from_str(ty_k->sval);
        int flags = to_symbol_flags(item->flags);
        Symbol *sym = stbl_add_var(ctx->stbl, k->sval, ts, flags);
        sym->parent = ctx->pkg_sym;
        sym->path = ctx->path;
        // a package-level variable is a global: reading it goes through get_global,
        // like a global of the current module, instead of leaking the ext global
        // itself as a value into a move/binary/call argument.
        ((VarSymbol *)sym)->scope = VAR_SCOPE_GLOBAL;
        sym->status = SYM_RESOLVED;
        add_var_fixup_entry(sym, ts, ctx);
    }

    vector_foreach(item, klc->objs + ITEM_CONST_VAR) {
        if (!item) continue;
        if (!(item->flags & KLC_FLAGS_PUB)) {
            continue;
        }

        KlcConst *k = klc_get_const(ctx->klc, item->name_index);
        KlcConst *ty_k = klc_get_const(ctx->klc, item->type_index);
        TypeSpec *ts = type_spec_from_str(ty_k->sval);
        KlcConst *konst_val = klc_get_const(ctx->klc, item->const_index);
        int flags = to_symbol_flags(item->flags);
        Symbol *sym = stbl_add_var(ctx->stbl, k->sval, ts, flags);
        sym->parent = ctx->pkg_sym;
        sym->path = ctx->path;
        ((VarSymbol *)sym)->lit = klc_const_to_literal(konst_val, ts);
        sym->status = SYM_RESOLVED;
        add_var_fixup_entry(sym, ts, ctx);
    }
}

// absolute path to klc file
static PkgSymbol *__load(char *path, ParserModule *pm)
{
    log_info("read klc file: %s", path);

    KlcFile *klc = read_klc_file(path, 0);
    if (!klc) {
        log_info("failed to read klc file: %s", path);
        return NULL;
    }

    HashMap *stbl = stbl_new();
    LoadContext ctx = { 0 };
    ctx.pm = pm;
    ctx.stbl = stbl;
    ctx.klc = klc;
    ctx.path = klc->pkg_path;
    ctx.is_builtin = str_equal(klc->pkg_path, "std/builtin");
    PkgSymbol *pkg_sym = stbl_add_pkg(pm->imported, klc->pkg_path);
    pkg_sym->stbl = stbl;
    pkg_sym->path = ctx.path;
    ctx.pkg_sym = pkg_sym;
    vector_init(&ctx.fixups, sizeof(FixupEntry));
    vector_init(&ctx.stage_2_fixups, sizeof(FixupEntry));

    load_enums(&ctx);
    load_globals(&ctx);
    load_klasses(&ctx);
    load_funcs(&ctx);
    stbl_show(stbl);
    do_fixup(&ctx);

    free_klc_file(klc);
    vector_fini(&ctx.fixups);
    vector_fini(&ctx.stage_2_fixups);

    return pkg_sym;
}

// path without .klc suffix
PkgSymbol *load_module(char *pkg_path, ParserModule *pm)
{
    char *koala_path = getenv("KOALA_PATH");
    if (!koala_path) {
        log_info("KOALA_PATH is not set");
        return __load(pkg_path, pm);
    }

    log_info("KOALA_PATH: %s", koala_path);

    BUF(buf);
    PkgSymbol *sym = NULL;
    char *prefix = NULL;
    int count = str_sep(&koala_path, ':', &prefix);
    while (count > 0) {
        buf_write_nstr(&buf, prefix, count);
        // append a separator if the prefix has no trailing slash
        if (prefix[count - 1] != '/') buf_write_char(&buf, '/');
        buf_write_str(&buf, pkg_path);
        buf_write_str(&buf, ".klc");
        sym = __load(BUF_STR(buf), pm);
        if (sym) {
            log_info("found package '%s' in KOALA_PATH: %s", pkg_path, prefix);
            break;
        }

        RESET_BUF(buf);
        count = str_sep(&koala_path, ':', &prefix);
    }

    FINI_BUF(buf);

    return sym;
}

#ifdef __cplusplus
}
#endif
