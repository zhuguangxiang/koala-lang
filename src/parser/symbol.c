/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "symbol.h"
#include "atom.h"
#include "buffer.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

static Vector all_symbols = VECTOR_INIT_PTR;

static void add_to_global(void *_sym)
{
    Vector *vec = &all_symbols;
    Symbol *sym = _sym;
    sym->id = vector_size(vec);
    vector_push_back(vec, &sym);
}

void *get_symbol_by_id(int id)
{
    void *p = vector_get(&all_symbols, id);
    if (!p) return NULL;
    return p;
}

static void __free_inner_stbl(Symbol *sym)
{
    if (!sym) return;

    switch (sym->kind) {
        case SYM_VAR: {
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_FUNC: {
            stbl_free(sym->stbl);
            sym->stbl = NULL;
            break;
        }
        case SYM_CLASS:
        case SYM_TRAIT: {
            stbl_free(sym->stbl);
            sym->stbl = NULL;
            break;
        }
        case SYM_TYPE_PARAM: {
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_PACKAGE: {
            stbl_free(sym->stbl);
            sym->stbl = NULL;
            break;
        }
        case SYM_INSTANCE: {
            stbl_free(sym->stbl);
            sym->stbl = NULL;
            break;
        }
        case SYM_INSTANCE_FUNC: {
            stbl_free(sym->stbl);
            sym->stbl = NULL;
            break;
        }
        case SYM_SHADOW_VAR: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_INHERITED: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_IMPORTED: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_ENUM:
        case SYM_TYPE_ALIAS: {
            ASSERT(!sym->stbl);
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }
}

/* Source literals borrow their string from the AST expression; klc-loaded
   symbols (SYM_FLAGS_EXT) own the literal, and klc strings are atoms. */
static void __literal_free(Literal *lit, int owned)
{
    if (!lit) return;
    if (owned && lit->which == LIT_BYTES) mm_free(lit->sval);
    mm_free(lit);
}

/* A func-symbol clone (instance method / specialized) inherits the origin's
   flags: an EXT clone owns its default literals, a source clone keeps borrowing
   them from the parameter's VarSymbol. */
Literal *literal_for_clone(Literal *lit, int sym_flags)
{
    if (!lit || !(sym_flags & SYM_FLAGS_EXT)) return lit;
    Literal *copy = mm_alloc_obj(copy);
    *copy = *lit;
    if (lit->which == LIT_BYTES) copy->sval = str_ndup(lit->sval, lit->len);
    return copy;
}

static void __symbol_free(Symbol *sym)
{
    if (!sym) return;
    switch (sym->kind) {
        case SYM_VAR: {
            VarSymbol *var = (VarSymbol *)sym;
            __literal_free(var->lit, sym->flags & SYM_FLAGS_EXT);
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_FUNC: {
            FuncSymbol *fn = (FuncSymbol *)sym;

            vector_fini(&fn->tps);

            ArgInfo *arg;
            vector_foreach(arg, fn->params) {
                if (!arg) continue;
                /* source params share the literal with their VarSymbol */
                if (sym->flags & SYM_FLAGS_EXT) __literal_free(arg->dfl_val, 1);
                mm_free(arg);
            }
            vector_destroy(fn->params);

            void *ann_param;
            vector_foreach(ann_param, fn->ann_params) {
                mm_free(ann_param);
            }
            vector_destroy(fn->ann_params);

            /* noesc parameter names are borrowed atoms / klc strings, so only
             * the vector storage is owned here.
             */
            vector_destroy(fn->noesc_params);

            ASSERT(!sym->stbl);
            break;
        }
        case SYM_CLASS:
        case SYM_TRAIT: {
            KlassSymbol *kls = (KlassSymbol *)sym;

            vector_fini(&kls->tps);

            vector_fini(&kls->bases);
            vector_destroy(kls->fields);
            vector_destroy(kls->funcs);

            vector_fini(&kls->pip);
            vector_fini(&kls->lro);
            vector_fini(&kls->scm);

            IntfEntry *intf;
            vector_foreach(intf, &kls->intf_table) {
                if (!intf) continue;
                vector_fini(&intf->methods);
                vector_fini(&intf->parents);
                mm_free(intf);
            }
            vector_fini(&kls->intf_table);

            ASSERT(!sym->stbl);
            break;
        }
        case SYM_TYPE_PARAM: {
            TypeParamSymbol *tp = (TypeParamSymbol *)sym;
            vector_fini(&tp->bound);
            break;
        }
        case SYM_PACKAGE: {
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_INSTANCE: {
            InstanceSymbol *inst = (InstanceSymbol *)sym;
            vector_destroy(inst->tp_args);
            vector_destroy(inst->bases);
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_INSTANCE_FUNC: {
            InstanceFuncSymbol *inst_fn = (InstanceFuncSymbol *)sym;
            ArgInfo *arg;
            vector_foreach(arg, inst_fn->real_params) {
                if (!arg) continue;
                /* dfl_val is borrowed from the origin function */
                mm_free(arg);
            }
            vector_destroy(inst_fn->real_params);
            vector_destroy(inst_fn->real_args);
            ASSERT(!sym->stbl);
            break;
        }

        case SYM_SHADOW_VAR: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_INHERITED: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_IMPORTED: {
            // nothing
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_TYPE_ALIAS: {
            ASSERT(!sym->stbl);
            break;
        }
        case SYM_ENUM: {
            vector_fini(&((EnumSymbol *)sym)->members);
            vector_fini(&((EnumSymbol *)sym)->bases);
            ASSERT(!sym->stbl);
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    mm_free(sym);
}

void free_all_symbols(void)
{
    Symbol *s;

    vector_foreach(s, &all_symbols) {
        if (!s) continue;
        __free_inner_stbl(s);
    }

    vector_foreach(s, &all_symbols) {
        if (!s) continue;
        __symbol_free(s);
    }

    vector_fini(&all_symbols);
}

Symbol *stbl_add(HashMap *stbl, Symbol *sym)
{
    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        add_to_global(sym);
    }
    return sym;
}

Symbol *stbl_remove(HashMap *stbl, char *name)
{
    uint64_t hash = str_hash(name);
    Symbol key = { .name = name };
    hashmap_entry_init(&key, hash);

    Symbol *sym = hashmap_remove(stbl, &key);
    return sym;
}

Symbol *stbl_add_var(HashMap *stbl, char *name, TypeSpec *ts, int flags)
{
    VarSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_VAR;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->ts = ts;
        sym->flags = flags;
        add_to_global(sym);
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_shadow_var(HashMap *stbl, Symbol *origin, int is_null)
{
    ASSERT(origin->kind == SYM_VAR);
    ShadowVarSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(origin->name));
    sym->kind = SYM_SHADOW_VAR;
    sym->name = origin->name;
    sym->owner = stbl;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        TypeSpec *ts = ((VarSymbol *)origin)->ts;
        ASSERT(type_is_optional(ts));
        sym->ts = is_null ? ts : ts->opt.src;
        sym->origin = origin;
        sym->is_null = is_null;
        add_to_global(sym);
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_narrow_var(HashMap *stbl, Symbol *origin, TypeSpec *narrow_ts)
{
    ASSERT(origin->kind == SYM_VAR);
    ShadowVarSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(origin->name));
    sym->kind = SYM_SHADOW_VAR;
    sym->name = origin->name;
    sym->owner = stbl;

    // stbl == NULL creates a detached symbol, which is attached to a scope later
    if (stbl && hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->ts = narrow_ts;
        sym->origin = origin;
        sym->is_null = 0;
        sym->is_narrow = 1;
        add_to_global(sym);
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_func(HashMap *stbl, char *name, TypeSpec *ret, Vector *params, int flags)
{
    FuncSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_FUNC;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->flags = flags;
        sym->params = params;
        vector_init_ptr(&sym->tps);
        sym->ret = ret;
        sym->code_index = -1;
        // vector_init_ptr(&sym->locals);
        sym->stbl = stbl_new();
        add_to_global(sym);
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_inherited_func(HashMap *stbl, Symbol *sym, KlassSymbol *owner_kls,
                                KlassSymbol *origin_trait)
{
    ASSERT(sym->kind == SYM_FUNC);
    FuncSymbol *origin = (FuncSymbol *)sym;

    InheritedFunc *inherited = mm_alloc_obj(inherited);
    hashmap_entry_init(inherited, str_hash(origin->name));
    inherited->kind = SYM_INHERITED;
    inherited->name = atom(origin->name);

    if (hashmap_put_absent(stbl, inherited) < 0) {
        mm_free(inherited);
        inherited = NULL;
    } else {
        inherited->origin = origin;
        inherited->trait = origin_trait;
        // `owner_kls` is the trait whose symbol table holds this inherited method.
        // irgen needs it to compute interface slots in the receiver's static type's slot
        // space: the runtime itable is built from the owner's method order (see
        // build_class_intf_table() and _add_all_intf_to_trait()), not from the order of
        // the base trait that declares the method.
        inherited->parent = owner_kls;
        add_to_global(inherited);
    }

    return (Symbol *)inherited;
}

KlassSymbol *stbl_add_klass(HashMap *stbl, char *name, int flags, int is_trait)
{
    KlassSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = is_trait ? SYM_TRAIT : SYM_CLASS;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->fields = vector_create_ptr();
        sym->funcs = vector_create_ptr();
        sym->flags = flags;
        sym->stbl = stbl_new();
        vector_init_ptr(&sym->tps);
        vector_init_ptr(&sym->bases);
        vector_init_ptr(&sym->pip);
        vector_init_ptr(&sym->lro);
        vector_init_ptr(&sym->scm);
        vector_init_ptr(&sym->intf_table);
        vector_init_ptr(&sym->not_impl);
        add_to_global(sym);
    }

    return sym;
}

EnumSymbol *stbl_add_enum(HashMap *stbl, char *name, int flags)
{
    EnumSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_ENUM;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->flags = flags;
        vector_init(&sym->members, sizeof(EnumMemberSym));
        /* filled in by enum_add_root_bases(), the enum cannot declare a trait itself */
        vector_init_ptr(&sym->bases);
        add_to_global(sym);
    }

    return sym;
}

Symbol *stbl_add_type_alias(HashMap *stbl, char *name, TypeSpec *ts, int flags)
{
    Symbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_TYPE_ALIAS;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->ts = ts;
        sym->flags = flags;
        add_to_global(sym);
    }

    return sym;
}

TypeParamSymbol *stbl_add_type_param(HashMap *stbl, char *name, Symbol *owner)
{
    TypeParamSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_TYPE_PARAM;
    sym->name = name;
    sym->owner = owner;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        vector_init_ptr(&sym->bound);
        add_to_global(sym);
    }

    return sym;
}

PkgSymbol *stbl_add_pkg(HashMap *stbl, char *path)
{
    PkgSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(path));
    sym->kind = SYM_PACKAGE;
    sym->name = path;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        add_to_global(sym);
    }

    return sym;
}

Symbol *stbl_add_imported(HashMap *stbl, Symbol *origin, char *name)
{
    ImportedSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(name));
    sym->kind = SYM_IMPORTED;
    sym->name = name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        sym->origin = origin;
        add_to_global(sym);
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_instance(HashMap *stbl, Symbol *origin, char *mangled_name, Vector *tp_args,
                          TypeSpec *instance_ts)
{
    InstanceSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(mangled_name));
    sym->kind = SYM_INSTANCE;
    sym->name = mangled_name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        add_to_global(sym); // get sym->id
        sym->ts = type_type_spec();
        sym->origin = origin;
        sym->tp_args = type_spec_vec_copy(tp_args);
        sym->stbl = stbl_new();
        sym->instance_ts = instance_ts;
        sym->instance_ts->sym_id = sym->id;
        sym->instance_ts->checked = 1;
    }

    return (Symbol *)sym;
}

Symbol *stbl_add_func_instance(HashMap *stbl, FuncSymbol *origin, char *mangled_name,
                               Vector *real_arg_types, TypeSpec *ret_type)
{
    InstanceFuncSymbol *sym = mm_alloc_obj(sym);
    hashmap_entry_init(sym, str_hash(mangled_name));
    sym->kind = SYM_INSTANCE_FUNC;
    sym->name = mangled_name;

    if (hashmap_put_absent(stbl, sym) < 0) {
        mm_free(sym);
        sym = NULL;
    } else {
        add_to_global(sym); // get sym->id
        sym->origin = origin;
        sym->real_args = type_spec_vec_copy(real_arg_types);
        sym->flags = origin->flags;
        sym->ret_ts = ret_type;

        Vector *real_params = vector_create_ptr();
        ArgInfo *arg;
        vector_foreach(arg, origin->params) {
            if (!arg) continue;
            ArgInfo *_real_param = mm_alloc_obj(_real_param);
            _real_param->name = arg->name;
            _real_param->ts = vector_get(real_arg_types, i__);
            _real_param->has_dfl_val = arg->has_dfl_val;
            _real_param->dfl_val = arg->dfl_val;
            vector_push_back(real_params, &_real_param);
        }
        sym->real_params = real_params;

        sym->ts = func_type_spec_intern(real_arg_types, ret_type);
    }

    return (Symbol *)sym;
}

/*
static TypeSpec *find_two_lub(TypeSpec *a, TypeSpec *b)
{
    if (a == b) return a;

    Symbol *a_sym = get_symbol_by_id(a->sym_id);
    Symbol *b_sym = get_symbol_by_id(b->sym_id);

    Vector *a_lro = NULL;
    Vector *b_lro = NULL;

    if (a_sym->kind == SYM_CLASS || a_sym->kind == SYM_TRAIT) {
        a_lro = ((KlassSymbol *)a_sym)->lro;
    } else if (a_sym->kind == SYM_INSTANCE) {
        a_lro = ((InstanceSymbol *)a_sym)->origin->lro;
    } else {
        UNREACHABLE();
    }

    if (b_sym->kind == SYM_CLASS || b_sym->kind == SYM_TRAIT) {
        b_lro = ((KlassSymbol *)b_sym)->lro;
    } else if (b_sym->kind == SYM_INSTANCE) {
        b_lro = ((InstanceSymbol *)b_sym)->origin->lro;
    } else {
        UNREACHABLE();
    }

    for (int i = 0; i < vector_size(a_lro); i++) {
        TypeSpec *a_base_ts = vector_get(a_lro, i);
        for (int j = 0; j < vector_size(b_lro); j++) {
            TypeSpec *b_base_ts = vector_get(b_lro, j);
            if (a_base_ts == b_base_ts) {
                log_info("found lub '%s' for '%s' and '%s'", a_base_ts->signature,
                         a->signature, b->signature);
                return a_base_ts;
            }
        }
    }

    UNREACHABLE();
}
*/

/*
 * The lub of `types`: their common type, `any` when they differ. An optional type or `nil` makes
 * the lub optional: `int` and `nil` give `int?`, `str` and `int?` give `any?`, only `nil`s give
 * `any?`.
 */
TypeSpec *find_lub(Vector *types)
{
    if (vector_empty(types)) return any_type_spec();

    TypeSpec *ts = NULL;
    int optional = 0;

    TypeSpec *_ts;
    vector_foreach(_ts, types) {
        if (type_is_optional(_ts)) {
            optional = 1;
            // `nil` has no source type
            _ts = _ts->opt.src;
            if (!_ts) continue;
        }

        if (!ts) {
            ts = _ts;
        } else if (_ts != ts) {
            log_info("types has different arg types, lub is 'any'");
            ts = any_type_spec();
        }
        /*
        if (type_is_any(ts)) break;
        ts = find_two_lub(ts, _ts);
        ASSERT(ts);
        */
    }

    if (!ts) ts = any_type_spec();
    if (optional) ts = optional_type_spec_intern(ts);

    log_info("find lub: '%s'", ts->signature);
    return ts;
}

Symbol *stbl_get(HashMap *stbl, char *name)
{
    if (stbl == NULL) return NULL;
    Symbol key = { .name = name };
    hashmap_entry_init(&key, str_hash(name));
    return hashmap_get(stbl, &key);
}

void stbl_show(HashMap *stbl)
{
    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = hashmap_iter_entry(&it);
        switch (sym->kind) {
            case SYM_VAR: {
                VarSymbol *var = (VarSymbol *)sym;
                BUF(buf);
                type_spec_print(var->ts, &buf);
                log_info("variable symbol: '%s', type: '%s'", sym->name, BUF_STR(buf));
                FINI_BUF(buf);
                break;
            }
            case SYM_FUNC: {
                FuncSymbol *fn = (FuncSymbol *)sym;
                BUF(buf);
                type_spec_print(fn->ts, &buf);
                log_info("function symbol: '%s', proto: '%s'", sym->name, BUF_STR(buf));
                FINI_BUF(buf);
                break;
            }
            case SYM_CLASS: {
                KlassSymbol *kls = (KlassSymbol *)sym;
                log_info("class symbol: '%s'", sym->name);
                break;
            }
            case SYM_TRAIT: {
                KlassSymbol *kls = (KlassSymbol *)sym;
                log_info("trait symbol: '%s'", sym->name);
                break;
            }
            case SYM_INSTANCE: {
                InstanceSymbol *inst = (InstanceSymbol *)sym;
                log_info("instance symbol: '%s'", sym->name);
                break;
            }
            case SYM_INSTANCE_FUNC: {
                InstanceFuncSymbol *inst_fn = (InstanceFuncSymbol *)sym;
                log_info("function instance symbol: '%s'", sym->name);
                break;
            }
            case SYM_ENUM: {
                log_info("enum symbol: '%s'", sym->name);
                break;
            }
            case SYM_TYPE_ALIAS: {
                log_info("type alias symbol: '%s'", sym->name);
                break;
            }
            default: {
                UNREACHABLE();
                break;
            }
        }
    }
}

static IntfEntry *get_intf_entry(Vector *intfs, Symbol *trait_sym)
{
    IntfEntry *entry;
    vector_foreach(entry, intfs) {
        if (entry->trait == trait_sym) return entry;
    }
    return NULL;
}

static void build_class_intf_table(Symbol *sym)
{
    ASSERT(sym->kind == SYM_CLASS);

    KlassSymbol *kls = (KlassSymbol *)sym;
    if (vector_empty(&kls->bases)) return;

    log_info("building interface table for class '%s'", sym->name);

    Vector *intfs = &kls->intf_table;
    TypeSpec *ts;
    vector_foreach(ts, &kls->lro) {
        Symbol *_sym = get_symbol_by_id(ts->sym_id);
        if (_sym->kind != SYM_TRAIT) continue;
        log_info("add interface '%s' to class '%s'", _sym->name, sym->name);
        IntfEntry *entry = mm_alloc_obj(entry);
        entry->trait = _sym;
        vector_init_ptr(&entry->methods);
        entry->index = vector_size(intfs);
        vector_init_ptr(&entry->parents);
        vector_push_back(intfs, &entry);

        KlassSymbol *trait_kls = (KlassSymbol *)_sym;
        Symbol *fn;
        vector_foreach(fn, trait_kls->funcs) {
            Symbol *kls_fn = stbl_get(kls->stbl, fn->name);
            if (!kls_fn) {
                vector_push_back(&entry->methods, &fn);
                log_warn("class '%s' does not implement method '%s' of interface '%s'", sym->name,
                         fn->name, _sym->name);
                continue;
            }
            log_info("add method '%s'%s for interface '%s' in class '%s'", fn->name,
                     fn->kind == SYM_INHERITED ? " (inherited)" : "", _sym->name, sym->name);
            vector_push_back(&entry->methods, &kls_fn);
        }
    }

    IntfEntry *entry;
    vector_foreach(entry, &kls->intf_table) {
        Symbol *sym = entry->trait;
        KlassSymbol *trait_kls = (KlassSymbol *)sym;
        TypeSpec *ts;
        vector_foreach(ts, &trait_kls->lro) {
            Symbol *_sym = get_symbol_by_id(ts->sym_id);
            if (_sym == sym) continue;
            log_info("add parent trait '%s' for trait '%s' in class '%s'", _sym->name,
                     entry->trait->name, sym->name);
            ASSERT(_sym && _sym->kind == SYM_TRAIT);
            IntfEntry *e = get_intf_entry(intfs, _sym);
            ASSERT(e);
            vector_push_back(&entry->parents, &e);
        }
    }
}

void build_intf_table(HashMap *stbl)
{
    log_info("building interface table for classes...");

    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = (Symbol *)hashmap_iter_entry(&it);
        if (sym->kind != SYM_CLASS) continue;
        build_class_intf_table(sym);
    }
}

// Normalize a type spec to the canonical one that denotes the same interface.
//
// `A?`, `A<int>`, `A<T>`(open generic ref) and `A`'s own instance ts all denote the
// interface of the origin klass `A`, and it is that canonical instance ts which is
// stored in the lro and used to key the interface tables.
TypeSpec *intf_canonical_ts(TypeSpec *ts)
{
    if (!ts) return NULL;

    // the optional wrapper only changes nullability, not the interface slot table
    if (type_is_optional(ts)) ts = ts->opt.src;
    if (!ts) return NULL;

    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return ts;

    if (sym->kind == SYM_INSTANCE) sym = ((InstanceSymbol *)sym)->origin;

    if (sym && (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT)) {
        KlassSymbol *kls = (KlassSymbol *)sym;
        if (kls->instance_ts) return kls->instance_ts;
    }

    return ts;
}

int get_intf_index(Symbol *sym, TypeSpec *trait_ts)
{
    ASSERT(sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT);
    KlassSymbol *kls = (KlassSymbol *)sym;

    TypeSpec *canon_ts = intf_canonical_ts(trait_ts);
    Symbol *trait_sym = get_symbol_by_id(canon_ts->sym_id);

    // the intf table is the authoritative source of the runtime slot index, but it is
    // only built for the classes of the module being compiled(see build_intf_table()).
    if (sym->kind == SYM_CLASS && !vector_empty(&kls->intf_table)) {
        IntfEntry *entry = get_intf_entry(&kls->intf_table, trait_sym);
        if (entry) return entry->index;
    }

    int index = 0;

    TypeSpec *ts;
    vector_foreach(ts, &kls->lro) {
        if (!ts) continue;

        if (ts == trait_ts || ts == canon_ts) return index;
        if (trait_sym && get_symbol_by_id(ts->sym_id) == trait_sym) return index;

        ++index;
    }

    // Not an internal error: a wrong index would silently call another method at
    // runtime, so report it and let the caller emit a diagnostic.
    log_error(
        "type '%s' does not implement interface '%s'", sym->name,
        trait_sym ? trait_sym->name : (canon_ts->signature ? canon_ts->signature : "<unknown>"));
    return -1;
}

static void dump_class_intf_table(Symbol *sym)
{
    ASSERT(sym->kind == SYM_CLASS);
    KlassSymbol *kls = (KlassSymbol *)sym;

    printf("--- Intf-Table of class %s ---\n", sym->name);

    IntfEntry *entry;
    vector_foreach(entry, &kls->intf_table) {
        printf("\n  [%d] %s\n", entry->index, entry->trait->name);

        printf("        methods:\n");

        Symbol *meth;
        vector_foreach(meth, &entry->methods) {
            if (!meth) {
                printf("          [%d] <empty>\n", i__);
                continue;
            }

            if (meth->kind == SYM_INHERITED) {
                InheritedFunc *inherited_fn = (InheritedFunc *)meth;
                meth = (Symbol *)inherited_fn->origin;
            }

            ASSERT(meth->kind == SYM_FUNC);
            FuncSymbol *fn = (FuncSymbol *)meth;
            printf("          [%d] %s, code_index=%d\n", i__, fn->name, fn->code_index);
        }

        printf("        parents:\n");
        IntfEntry *parent;
        vector_foreach(parent, &entry->parents) {
            printf("          [%d] %s\n", i__, parent->trait->name);
        }
    }
    printf("\n");
}

void dump_intf_table(HashMap *stbl)
{
    printf("\n");

    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = (Symbol *)hashmap_iter_entry(&it);
        if (sym->kind != SYM_CLASS) continue;
        KlassSymbol *kls = (KlassSymbol *)sym;
        dump_class_intf_table(sym);
    }
}

#ifdef __cplusplus
}
#endif
