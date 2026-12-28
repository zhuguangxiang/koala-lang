/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "parser.h"
#include "cmd.h"
#include "log.h"
#include "str.h"

/* clang-format off */
#include "koala_yacc.h"
#include "koala_lex.h"
/* clang-format on */

#ifdef __cplusplus
extern "C" {
#endif

/* saved in ps->imported */
typedef struct _Imported {
    HashMapEntry hnode;
    char *key;
    /* module or others */
    Symbol *sym;
} Imported;

typedef struct _InferredInfo {
    HashMapEntry hnode;
    /* klass_name.func_name */
    char *key;
    /* callback */
    Vector *(*infer)(FuncSymbol *fn, Vector *args, TypeSpec *recv_ts, ParserState *ps);
} InferredInfo;

/* inferred tp of func */
static HashMap *inferred;

static Vector *infer_tuple___getitem__(FuncSymbol *fn, Vector *args, TypeSpec *recv_ts,
                                       ParserState *ps)
{
    ASSERT(vector_size(args) == 1);
    ASSERT(vector_size(&fn->tps) == 1);

    Expr *e = vector_get(args, 0);
    if (!type_is_int(e->ts)) {
        kl_error(e->loc, "index of tuple must be int, but got '%s'", e->ts->signature);
        return NULL;
    }

    /* A variadic parameter is a tuple whose length is only known at the call site.
       Its type symbol is tuple[elem], so tp_args holds the element type rather than
       one entry per item: no arity bound applies and every index yields that type. */
    if (recv_ts && type_is_valist(recv_ts)) {
        TypeSpec *_ts = recv_ts->va_list.src;
        Vector *res = vector_create_ptr();
        vector_push_back(res, &_ts);
        return res;
    }

    Symbol *parent = fn->parent;
    ASSERT(parent && parent->kind == SYM_INSTANCE);
    InstanceSymbol *inst_sym = (InstanceSymbol *)parent;

    if (e->kind == EXPR_LITERAL_KIND) {
        LitExpr *lit = (LitExpr *)e;
        ASSERT(lit->which == LIT_EXPR_INT);
        int index = (int)lit->ival;

        if (!(index >= 0 && index < vector_size(inst_sym->tp_args))) {
            kl_error(e->loc, "tuple index out of range, got %d but expected 0 <= index < %d", index,
                     vector_size(inst_sym->tp_args));
            return NULL;
        }

        TypeSpec *_ts = vector_get(inst_sym->tp_args, index);
        Vector *res = vector_create_ptr();
        vector_push_back(res, &_ts);
        return res;
    } else {
        // if index is not literal, we use infered tuple's tp type.
        TypeSpec *_ts = inst_sym->arg;
        ASSERT(_ts);
        Vector *res = vector_create_ptr();
        vector_push_back(res, &_ts);
        return res;
    }
}

static int __inferred_info_equal__(InferredInfo *a, InferredInfo *b)
{
    return !strcmp(a->key, b->key);
}

static HashMap *inferred_map(void)
{
    HashMap *map = mm_alloc_obj(map);
    hashmap_init(map, (HashMapEqualFunc)__inferred_info_equal__);

    InferredInfo *info = mm_alloc_obj(info);
    info->key = "tuple.__getitem__";
    info->infer = infer_tuple___getitem__;
    hashmap_put(map, info);
    return map;
}

static void _inferred_info_free_(void *entry, void *data)
{
    UNUSED(data);
    mm_free(entry);
}

static void free_inferred_map(void)
{
    hashmap_fini(inferred, _inferred_info_free_, NULL);
    mm_free(inferred);
}

Vector *infer_func_tp(FuncSymbol *fn, Vector *args, TypeSpec *recv_ts, ParserState *ps)
{
    char name[256] = { 0 };
    Symbol *parent = fn->parent;
    ASSERT(parent && parent->kind == SYM_INSTANCE);
    InstanceSymbol *inst_sym = (InstanceSymbol *)parent;
    snprintf(name, sizeof(name), "%s.%s", inst_sym->origin->name, fn->name);
    InferredInfo key = { .key = name };
    InferredInfo *info = hashmap_get(inferred, &key);
    ASSERT(info);
    return info->infer(fn, args, recv_ts, ps);
}

// path without .klc suffix
PkgSymbol *import_package(ParserModule *pm, char *path)
{
    Symbol *sym = stbl_get(pm->imported, path);
    if (sym) {
        log_info("module '%s' already imported", path);
        ASSERT(sym->kind == SYM_PACKAGE);
        return (PkgSymbol *)sym;
    }

    PkgSymbol *pkg_sym = load_module(path, pm);
    if (!pkg_sym) {
        fprintf(stderr, "error: cannot import module '%s'\n", path);
        char *koala_path = getenv("KOALA_PATH");
        if (koala_path) {
            fprintf(stderr, "please check KOALA_PATH: %s\n", koala_path);
        } else {
            fprintf(stderr, "KOALA_PATH is not set\n");
        }
        return NULL;
    }

    ASSERT(pkg_sym->path);
    TypeSpec *ts = pkg_type_spec(pkg_sym->path);
    pkg_sym->ts = ts;
    ts->sym_id = pkg_sym->id;
    log_info("imported module '%s'(package-name: %s) successfully", path, pkg_sym->path);
    return pkg_sym;
}

static void do_trait_inherit_methods(KlassSymbol *sym)
{
    log_info("do_trait_inherit_methods for trait '%s'", sym->name);

    Vector *funcs = vector_create_ptr();

    TypeSpec *base_ts;
    vector_foreach(base_ts, &sym->lro) {
        if (!base_ts) continue;

        Symbol *base_sym = get_symbol_by_id(base_ts->sym_id);
        if (!base_sym) {
            UNREACHABLE();
            continue;
        }

        if (base_sym == (Symbol *)sym) {
            // self type, skip
            continue;
        }

        ASSERT(base_sym->kind == SYM_TRAIT);
        KlassSymbol *trait_sym = (KlassSymbol *)base_sym;

        Symbol *fn_sym;
        vector_foreach(fn_sym, trait_sym->funcs) {
            if (fn_sym->kind != SYM_FUNC) continue;
            // check method name conflict
            Symbol *existing_fn = stbl_get(sym->stbl, fn_sym->name);
            ASSERT(!existing_fn);

            // inherit method; `sym` owns it and defines its interface slot order
            Symbol *inherited_fn = stbl_add_inherited_func(sym->stbl, fn_sym, sym, trait_sym);
            vector_push_back(funcs, &inherited_fn);
            log_info("inherited method '%s' from trait '%s'", fn_sym->name, trait_sym->name);
        }
    }

    vector_concat(funcs, sym->funcs);
    vector_destroy(sym->funcs);
    sym->funcs = funcs;
}

static void fixup_traits_inherited_methods(HashMap *stbl)
{
    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);

    while (hashmap_iter_next(&it)) {
        Symbol *sym = hashmap_iter_entry(&it);
        if (sym->kind != SYM_TRAIT) continue;
        do_trait_inherit_methods((KlassSymbol *)sym);
    }
}

static inline void load_builtin_module(ParserModule *pm)
{
    PkgSymbol *pkg_sym = import_package(pm, "std/builtin");
    if (!pkg_sym) return;
    pm->builtin = pkg_sym->stbl;
    install_builtin_types(pm->builtin);
    fixup_traits_inherited_methods(pkg_sym->stbl);
    pkg_sym->status = SYM_RESOLVED;
}

int init_parser(ParserModule *pm)
{
    vector_init_ptr(&pm->pss);
    pm->imported = stbl_new();
    pm->stbl = stbl_new();
    inferred = inferred_map();
    if (!is_build_stdlib()) {
        load_builtin_module(pm);
        if (!pm->builtin) return -1;
    } else {
        // build builtin module
        pm->builtin = pm->stbl;
    }
    return 0;
}

void fini_parser(ParserModule *pm)
{
    ParserState *ps;
    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        free_parser_state(ps);
    }
    vector_fini(&pm->pss);

    stbl_free(pm->imported);
    stbl_free(pm->stbl);
    free_inferred_map();
    free_all_symbols();
}

void kl_error_detail(ParserState *ps, Loc *loc) {}

static ParserScope *new_scope(ScopeKind kind, BlockType block)
{
    ParserScope *scope = mm_alloc_obj(scope);
    scope->kind = kind;
    scope->block_type = block;
    if (kind == SCOPE_BLOCK) scope->stbl = stbl_new();
    return scope;
}

static void free_scope(ParserScope *scope)
{
    // only block scope needs to free symbol table
    if (scope->kind == SCOPE_BLOCK) stbl_free(scope->stbl);
    mm_free(scope);
}

#ifndef NOLOG
static const char *scopes[] = {
    "TOP", "CLASS", "TRAIT", "FUNC", "BLOCK", "ANONY",
};

static const char *blocks[] = {
    "UNK",          "BLOCK",       "IF-BLOCK",        "ELSE-BLOCK",
    "IF-LET-BLOCK", "WHILE-BLOCK", "WHILE-LET-BLOCK", "FOR-BLOCK",
    "SWITCH-BLOCK", "CASE-BLOCK",  "WITH-BLOCK",
};
#endif

ParserScope *enter_scope(ParserState *ps, ScopeKind kind, BlockType block, char *name)
{
    ParserScope *scope = new_scope(kind, block);
    ++ps->depth;
    scope->next = ps->scope;
    scope->name = name;
    scope->depth = ps->depth;
    ps->scope = scope;

#ifndef NOLOG
    const char *str;
    if (kind != SCOPE_BLOCK)
        str = scopes[kind];
    else
        str = blocks[block];
    log_info("====== Enter scope-%d(%s, %s) ======", scope->depth, str, scope->name);
#endif
    return scope;
}

void exit_scope(ParserState *ps)
{
    ParserScope *scope = ps->scope;

#ifndef NOLOG
    const char *str;

    if (scope->kind != SCOPE_BLOCK)
        str = scopes[scope->kind];
    else
        str = blocks[scope->block_type];
    log_info("====== Exit scope-%d(%s, %s) ======", scope->depth, str, scope->name);
#endif

    ps->scope = scope->next;
    free_scope(scope);
    --ps->depth;
}

FuncSymbol *get_current_function(ParserState *ps)
{
    ParserScope *sc = ps->scope;
    while (sc) {
        if (sc->kind == SCOPE_FUNC) {
            return (FuncSymbol *)sc->sym;
        }
        sc = sc->next;
    }
    return NULL;
}

Symbol *find_symbol(ParserState *ps, Ident *id)
{
    ParserScope *sc = ps->scope;

    /* find id from current scope */
    Symbol *sym = stbl_get(sc->stbl, id->name);
    if (sym) {
        log_info("find symbol '%s' in scope-%d(%s-%s)", id->name, sc->depth, scopes[sc->kind],
                 sc->name);
        id->where = CURRENT_SCOPE;
        id->scope = sc;

        if (sym->kind == SYM_SHADOW_VAR) {
            log_info("  note: symbol '%s' is a shadow variable.", id->name);
            ShadowVarSymbol *shadow_sym = (ShadowVarSymbol *)sym;
            log_info("  value is null: %s", shadow_sym->is_null ? "true" : "false");
        }

        return sym;
    }

    /* find ident from up scope */
    ParserScope *up = sc->next;
    while (up) {
        sym = stbl_get(up->stbl, id->name);
        if (sym) {
            log_info("find symbol '%s' in up scope-%d(%s-%s)", id->name, up->depth,
                     scopes[up->kind], up->name);
            id->where = UP_SCOPE;
            id->scope = up;

            if (sym->kind == SYM_SHADOW_VAR) {
                log_info("  note: symbol '%s' is a shadow variable.", id->name);
                ShadowVarSymbol *shadow_sym = (ShadowVarSymbol *)sym;
                log_info("  value is null: %s", shadow_sym->is_null ? "true" : "false");
            }

            return sym;
        }
        up = up->next;
    }

    ParserModule *pm = ps->pm;
    /* find ident from auto-imported(builtin) */
    sym = stbl_get(pm->builtin, id->name);
    if (sym) {
        log_info("find symbol '%s' in 'std/builtin' module", id->name);
        id->where = BLTIN_SCOPE;
        id->scope = NULL;
        ASSERT(sym->flags & SYM_FLAGS_EXT);
        ASSERT(sym->path);
        return sym;
    }

    /* find ident from imported scope */
    sym = stbl_get(ps->imported, id->name);
    if (sym) {
        log_info("find symbol '%s' in imported scope", id->name);
        id->where = IMPORTED_SCOPE;
        id->scope = NULL;
        return ((ImportedSymbol *)sym)->origin;
    }

    // Resolve explicit imports before loading prelude, and never import prelude
    // while bootstrapping builtin or compiling prelude itself.
    if (!pm->prelude && !is_build_stdlib() && strcmp(pm->pkg_path, "std/prelude")) {
        PkgSymbol *pkg_sym = import_package(pm, "std/prelude");
        if (pkg_sym) pm->prelude = pkg_sym->stbl;
    }

    if (pm->prelude) {
        sym = stbl_get(pm->prelude, id->name);
        if (sym) {
            log_info("find symbol '%s' in 'std/prelude' module", id->name);
            id->where = PRELUDE_SCOPE;
            id->scope = NULL;
            ASSERT(sym->flags & SYM_FLAGS_EXT);
            ASSERT(sym->path);
            return sym;
        }
    }

    return NULL;
}

static Symbol *get_valist_symbol(TypeSpec *src, ParserState *ps)
{
    TypeSpec *_tuple = klass_type_spec("std/builtin", "tuple");

    Symbol *origin = get_symbol_by_id(_tuple->sym_id);
    ASSERT(origin);

    Vector tp_args;
    vector_init_ptr(&tp_args);
    vector_push_back(&tp_args, &src);
    InstanceSymbol *sym = find_or_add_instance(ps->pm->stbl, origin, &tp_args, ps->pm);
    vector_fini(&tp_args);
    ASSERT(sym);
    return (Symbol *)sym;
}

Symbol *get_type_symbol(TypeSpec *ts, ParserState *ps)
{
    Symbol *sym;
    if ((ts->kind == TYPE_VA_LIST) && (ts->sym_id < 0)) {
        sym = get_valist_symbol(ts->va_list.src, ps);
        ts->sym_id = sym->id;
    } else {
        sym = get_symbol_by_id(ts->sym_id);
    }
    return sym;
}

Symbol *find_type_symbol(ParserState *ps, TypeIdent *pkg, TypeIdent *name)
{
    if (pkg->name == NULL || str_equal(pkg->name, "std/builtin") ||
        str_equal(pkg->name, ps->pm->pkg_path)) {
        // find in current module
        Ident id = { .name = name->name, .loc = name->loc };
        return find_symbol(ps, &id);
    }

    // find package
    char *_name = strrchr(pkg->name, '/');
    _name = _name ? _name + 1 : pkg->name;
    Symbol *sym = stbl_get(ps->imported, _name);
    if (!sym) return NULL;
    ASSERT(sym->kind == SYM_IMPORTED);
    Symbol *origin = ((ImportedSymbol *)sym)->origin;
    if (origin->kind != SYM_PACKAGE) {
        kl_error(pkg->loc, "symbol '%s' is not a package", origin->name);
        return NULL;
    }
    PkgSymbol *pkg_sym = (PkgSymbol *)origin;
    sym = stbl_get(pkg_sym->stbl, name->name);
    return sym;
}

Symbol *find_ext_symbol(ParserState *ps, char *path, char *name)
{
    TypeIdent pkg = { .name = path, .loc = { 0 } };
    TypeIdent _name = { .name = name, .loc = { 0 } };
    return find_type_symbol(ps, &pkg, &_name);
}

static void parse_import(ParserState *ps, Stmt *stmt)
{
    // import is already resolved in parse_top_stmt
    // do nothing.
}

static void parse_link(ParserState *ps, Stmt *stmt)
{
    // link is already resolved in parse_top_stmt
    // do nothing.
}

/**
 * Determines if a TypeSpec is a value type.
 * Value types (primitive types like int, float, bool) require exact
 * memory layout matching and are strictly invariant as generic parameters.
 */
static int is_value_type(TypeSpec *type)
{
    if (!type) return 0;
    switch (type->kind) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BFLOAT16:
        case TYPE_BOOL:
            return 1;
        default:
            return 0;
    }
}

/**
 * Checks for strict identity between two types.
 * Required for value-type generic parameters to ensure binary compatibility.
 */
static int type_spec_equal_strict(TypeSpec *a, TypeSpec *b)
{
    if (a == b) return 1;
    if (a->kind != b->kind || a->sym_id != b->sym_id) return 0;

    // Numerical values must have identical representation (sign and width)
    if (a->kind == TYPE_INT || a->kind == TYPE_FLOAT || a->kind == TYPE_BFLOAT16) {
        return a->int_flt_info.width == b->int_flt_info.width &&
               a->int_flt_info.sign == b->int_flt_info.sign;
    }
    return 1;
}

/* dst is compatible when it is compatible with ANY declared base. */
static int _base_compatible(TypeSpec *dst, Vector *bases)
{
    if (!bases) return 0;

    TypeSpec *base;
    vector_foreach(base, bases) {
        if (!base) continue;
        /* Use full compatibility check to handle generic base specialization */
        if (type_spec_compatible(dst, base)) {
            return 1;
        }
    }
    return 0;
}

/*
 * Widening to a declared base: compatible iff dst is (or is compatible with)
 * one of src's bases. Covers class inheritance and concrete -> trait
 * conformance alike (e.g. int64 -> Arithmetic[int]): the bases list is the
 * single declared source of truth, nothing hidden.
 */
static int ts_in_bases(TypeSpec *dst, TypeSpec *src)
{
    Symbol *sym = get_symbol_by_id(src->sym_id);
    if (!sym) return 0;

    Vector *bases = NULL;
    if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        bases = &((KlassSymbol *)sym)->bases;
    } else if (sym->kind == SYM_INSTANCE) {
        bases = ((InstanceSymbol *)sym)->bases;
    }

    return _base_compatible(dst, bases);
}

/* 'T?' accepts T itself, the null type and any 'U?' with U compatible to T. */
static int _optional_compatible_check(TypeSpec *dst, TypeSpec *src)
{
    ASSERT(dst->opt.src != NULL);

    if (src->kind != TYPE_OPTIONAL) {
        /* dst is optional, src is not: implicit wrapping */
        return type_spec_compatible(dst->opt.src, src);
    }

    /* Null type is subtype of all optional types by language design */
    if (src->opt.src == NULL) {
        return 1;
    }

    /* both dst and src are optional: covariant on inner type */
    return type_spec_compatible(dst->opt.src, src->opt.src);
}

/*
 * Rule 2: strict kind matching (semantic barrier). Kinds may only differ
 * through type parameter bounds, widening to declared base, or on the
 * dst side: generic refs, unions and klass types.
 */
static int _diff_kind_compatible_check(TypeSpec *dst, TypeSpec *src)
{
    /* an enum conforms to its root traits: Printable, Hashable and Equatable[E] */
    if (src->kind == TYPE_ENUM) {
        Symbol *src_sym = get_symbol_by_id(src->sym_id);
        if (src_sym && src_sym->kind == SYM_ENUM &&
            _base_compatible(dst, &((EnumSymbol *)src_sym)->bases)) {
            return 1;
        }

        /* enum -> int is allowed only for int64, its underlying type */
        return type_spec_compatible(dst, int64_type_spec());
    }

    /* nothing but a valid literal(checked by parse_lit_int) converts to an enum */
    if (dst->kind == TYPE_ENUM) return 0;

    /* A type parameter src satisfies dst via one of its bounds */
    if (src->kind == TYPE_GENERIC_VAR) {
        TypeParamSymbol *sym = get_symbol_by_id(src->sym_id);
        if (sym) {
            TypeSpec *bound;
            vector_foreach(bound, &sym->bound) {
                if (!bound) continue;
                if (type_spec_compatible(dst, bound)) return 1;
            }
        }
    }

    /* Widening to a declared base, e.g. ConcreteClass -> Trait[T] */
    if (ts_in_bases(dst, src)) return 1;

    /*
     * bfloat16 is its own kind, so widening to float32/float64 is a cross-kind
     * conversion. It is exact: bf16's 8 exponent bits and 7 mantissa bits fit
     * both wider formats, every bf16 value is representable. The reverse
     * direction (float -> bfloat16, including float16 <-> bfloat16) loses
     * information and stays rejected: it needs an explicit cast.
     */
    if (src->kind == TYPE_BFLOAT16 && dst->kind == TYPE_FLOAT) {
        return dst->int_flt_info.width >= 4;
    }

    switch (dst->kind) {
        case TYPE_GENERIC_REF: {
            /* Only a class/instance src can match an open generic ref */
            if (src->kind != TYPE_KLASS) return 0;
            if (dst->sym_id == src->sym_id) return 1;
            Symbol *sym = get_symbol_by_id(src->sym_id);
            if (!sym || sym->kind != SYM_CLASS) return 0;
            return _base_compatible(dst, &((KlassSymbol *)sym)->bases);
        }
        case TYPE_UNION: {
            /* dst accepts any type listed in the union */
            TypeSpec *arg;
            vector_foreach(arg, dst->union_type.args) {
                if (!arg) continue;
                if (type_spec_compatible(arg, src)) return 1;
            }
            return 0;
        }
        case TYPE_KLASS: {
            /* Primitive-to-wrapper promotion: e.g. int -> Integer.
             * Check if dst (wrapper class) appears in src's declared bases. */
            if (src->kind != TYPE_INT && src->kind != TYPE_FLOAT && src->kind != TYPE_BFLOAT16) {
                return 0;
            }
            Symbol *src_sym = get_symbol_by_id(src->sym_id);
            if (!src_sym) return 0;
            /* Reuse ts_in_bases: checks if dst is in src's base list */
            return ts_in_bases(dst, src);
        }
        default: {
            return 0;
        }
    }
}

/*
static int is_subtype_of(int child_id, int parent_id)
{
    if (child_id == parent_id) return 1;

    Symbol *s = get_symbol_by_id(child_id);
    if (!s) {
        UNREACHABLE();
        return 0;
    }

    if (s->kind != SYM_CLASS && s->kind != SYM_TRAIT) {
        UNREACHABLE();
        return 0;
    }

    KlassSymbol *sym = (KlassSymbol *)s;
    if (vector_empty(&sym->bases)) return 0;

    Symbol *base;
    vector_foreach(base, &sym->bases) {
        if (!base) continue;
        if (is_subtype_of(base->id, parent_id)) return 1;
    }

    return 0;
}
*/

/*
 * Rule 5: structural recursion for specialized types (generics).
 * Generic arguments are INVARIANT: List[int32] != List[int64],
 * List[Dog] != List[Animal].
 */
static int compatible_generic_ref(TypeSpec *dst, TypeSpec *src)
{
    int d_args_size = vector_size(dst->generic_ref.args);
    int s_args_size = vector_size(src->generic_ref.args);

    if (d_args_size != s_args_size) {
        /* Arity differs: attempt widening src to a matching base of dst.
         * Uses full type_spec_compatible to correctly handle cases where
         * dst is GenericRef and base is bare Klass or vice versa. */
        Symbol *sym = get_symbol_by_id(src->sym_id);
        if (!sym) return 0;

        if (sym->kind == SYM_CLASS) {
            return _base_compatible(dst, &((KlassSymbol *)sym)->bases);
        }
        if (sym->kind == SYM_INSTANCE) {
            /* the instance's bases are specialized with its own type
             * arguments, e.g. 'DictKeysIter[K, V]'(whose bases contain
             * 'Iterator[K]') matches 'Iterator[K]'. The origin class's
             * unspecialized bases must not be used here. */
            InstanceSymbol *inst_sym = (InstanceSymbol *)sym;
            return _base_compatible(dst, inst_sym->bases);
        }
        return 0;
    }

    /* Invariant: generic parameters must be strictly equal */
    for (int i = 0; i < d_args_size; i++) {
        TypeSpec *d_arg = vector_get(dst->generic_ref.args, i);
        TypeSpec *s_arg = vector_get(src->generic_ref.args, i);
        if (!type_spec_equal_strict(d_arg, s_arg)) return 0;
    }

    return 1;
}

static int compatible_tuple(TypeSpec *dst, TypeSpec *src);

/*
 * An element of a tuple: the same type, 'nil' for any 'T?', or a nested tuple
 * checked the same way. Other types stay invariant as generic arguments.
 */
static int compatible_tuple_elem(TypeSpec *dst, TypeSpec *src)
{
    if (dst == src || type_spec_equal_strict(dst, src)) return 1;

    // 'nil' has the null type '_?', it fits any 'T?'
    if (type_is_optional(dst) && type_is_optional(src) && !src->opt.src) return 1;

    if (dst->kind == TYPE_KLASS && src->kind == TYPE_KLASS && dst->sym_id >= 0 &&
        src->sym_id >= 0 && type_is_tuple(dst) && type_is_tuple(src)) {
        return compatible_tuple(dst, src);
    }

    return 0;
}

/* tuples are compared element by element, e.g. (nil, 1) for (int?, int) */
static int compatible_tuple(TypeSpec *dst, TypeSpec *src)
{
    Symbol *dst_sym = get_symbol_by_id(dst->sym_id);
    Symbol *src_sym = get_symbol_by_id(src->sym_id);
    if (!dst_sym || dst_sym->kind != SYM_INSTANCE) return 0;
    if (!src_sym || src_sym->kind != SYM_INSTANCE) return 0;

    Vector *dst_args = ((InstanceSymbol *)dst_sym)->tp_args;
    Vector *src_args = ((InstanceSymbol *)src_sym)->tp_args;
    if (vector_size(dst_args) != vector_size(src_args)) return 0;

    for (int i = 0; i < vector_size(dst_args); i++) {
        TypeSpec *d = vector_get(dst_args, i);
        TypeSpec *s = vector_get(src_args, i);
        if (!compatible_tuple_elem(d, s)) return 0;
    }
    return 1;
}

/* same-kind klass comparison through src's inheritance chain */
static int compatible_klass(TypeSpec *dst, TypeSpec *src)
{
    /* -1 is the 'unresolved' sentinel, never a valid symbol id. It must be
     * rejected before the identity check (two distinct unresolved classes
     * would otherwise compare as equal) and before get_symbol_by_id(). */
    if (dst->sym_id < 0 || src->sym_id < 0) {
        log_error(
            "compatible_klass: unresolved TypeSpec (dst='%s' sym_id=%d, src='%s' "
            "sym_id=%d)",
            dst->signature, dst->sym_id, src->signature, src->sym_id);
        return 0;
    }

    /* Identity check by sym_id, NOT pointer equality.
     * Two TypeSpec objects representing the same class may be
     * distinct heap allocations across compilation units. */
    if (dst->sym_id == src->sym_id) return 1;

    if (type_is_tuple(dst) && type_is_tuple(src)) return compatible_tuple(dst, src);

    Symbol *sym = get_symbol_by_id(src->sym_id);
    if (!sym) return 0;

    Vector *bases = NULL;
    if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        bases = &((KlassSymbol *)sym)->bases;
    } else if (sym->kind == SYM_INSTANCE) {
        bases = ((InstanceSymbol *)sym)->bases;
    } else {
        log_warn("compatible_klass: unexpected symbol kind %d for sym_id %u", sym->kind,
                 src->sym_id);
        return 0;
    }

    return _base_compatible(dst, bases);
}

/* union comparison */
static int compatible_union(TypeSpec *dst, TypeSpec *src)
{
    /* Implement union type compatibility check here */
    ASSERT(0);
    return 0; /* Placeholder implementation */
}

/* dst and src share the same kind: dispatch on it */
static int _same_kind_compatible_check(TypeSpec *dst, TypeSpec *src)
{
    switch (dst->kind) {
        /*
         * Rule 3: numeric widening. Semantically compatible but memory
         * layout differs; codegen must insert explicit 'cast' instructions.
         */
        case TYPE_INT: {
            /* Fast path: same sign → pure width check (always safe if wider) */
            if (dst->int_flt_info.sign == src->int_flt_info.sign) {
                return dst->int_flt_info.width >= src->int_flt_info.width;
            }

            /*
             * Cross-sign: only unsigned→signed is potentially safe.
             * Signed→unsigned is NEVER safe (negative values can't map).
             */
            if (dst->int_flt_info.sign == 1 && src->int_flt_info.sign == 0) {
                /*
                 * uint(N) → int(M) is safe iff M > N.
                 * Because max(uint(N)) = 2^N - 1, and max_positive(int(M)) = 2^(M-1) - 1.
                 * We need 2^N - 1 <= 2^(M-1) - 1, i.e., N <= M - 1, i.e., M > N.
                 * Example: uint32(width=32) → int64(width=64): 64 > 32 ✓
                 *          uint64(width=64) → int64(width=64): 64 > 64 ✗
                 */
                return dst->int_flt_info.width > src->int_flt_info.width;
            }

            /* signed → unsigned: never implicitly safe */
            return 0;
        }

        case TYPE_FLOAT:
            /* Float widening remains sign-agnostic (floats have no sign distinction
             * in the same way integers do; all floats are signed IEEE-754).
             * Only width matters: f32 → f64 is safe, f64 → f32 is not. */
            return dst->int_flt_info.width >= src->int_flt_info.width;

        case TYPE_BFLOAT16:
            /* float16/bfloat16 can be promoted to float32/64 */
            return dst->int_flt_info.width >= src->int_flt_info.width;

        /* Rule 4: type parameters identified by index */
        case TYPE_GENERIC_VAR:
            return dst->generic_var.index == src->generic_var.index;

        /* Rule 5: structural recursion for specialized types */
        case TYPE_GENERIC_REF:
            return compatible_generic_ref(dst, src);

        case TYPE_KLASS:
            return compatible_klass(dst, src);

        case TYPE_PROTO:
            return type_spec_equal_exact(dst, src);

        case TYPE_UNION:
            return compatible_union(dst, src);

        /* enum is sealed: dst != src here means different enums */
        case TYPE_ENUM:
            return 0;

        default:
            log_error(
                "_same_kind_compatible_check: unhandled TypeKind %d "
                "(dst sym_id=%u, src sym_id=%u)",
                dst->kind, dst->sym_id, src->sym_id);
            ASSERT(0 && "Unhandled TypeKind in _same_kind_compatible_check");
            return 0;
    }
}

/**
 * Checks if the 'src' type is compatible with the 'dst' type.
 *
 * Rules for High-Performance Type System:
 * 1. Top Type: TYPE_ANY is the root and accepts any non-optional type. 'T?' and nil may hold nil,
 *    which TYPE_ANY cannot, so they need an explicit '!'.
 * 2. Strict Kind Matching: kinds must match except via bounds, base widening,
 *    or dst-side generic refs / unions / klass promotions.
 * 3. Numerical Widening: INT/FLOAT source width <= destination width allowed.
 *    Requires explicit cast in codegen due to memory layout mismatch.
 * 4. Generic Variance:
 *    - Reference Types (Classes): Invariant (e.g., List[Dog] -> List[Animal] not allowed).
 *    - Value Types (Primitives): Invariant (Generic parameters must be strictly compatible).
 * 5. Optional Covariance: T? accepts T, null, and U? where U <: T.
 */
int type_spec_compatible(TypeSpec *dst, TypeSpec *src)
{
    if (!dst || !src) return 0;

    if (dst == src) return 1;

    // Rule 1: TYPE_ANY is the Top Type (Root of the type hierarchy)
    if (dst->kind == TYPE_ANY) return src->kind != TYPE_OPTIONAL;

    /* Optional handling before kind dispatch */
    if (dst->kind == TYPE_OPTIONAL) return _optional_compatible_check(dst, src);

    /* Cross-kind compatibility */
    if (dst->kind != src->kind) return _diff_kind_compatible_check(dst, src);

    /* Same-kind compatibility */
    return _same_kind_compatible_check(dst, src);
}

static void parse_klass_meta(ParserState *ps, KlassDeclStmt *kls);

/* Parse a klass/trait's metadata in its *owner* file, under a fresh top-level
 * scope backed by the module symbol table. The owner's current scope stack is
 * detached so the referrer's locals/imports cannot leak in, which also guards
 * against A->B->A scope recursion. Only metadata is resolved here; bodies stay
 * for kl_parse_ast. */
static void parse_klass_meta_in_file(ParserState *ps, KlassDeclStmt *kls)
{
    ParserScope *saved_scope = ps->scope;
    int saved_depth = ps->depth;
    ps->scope = NULL;
    ps->depth = 0;

    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;
    parse_klass_meta(ps, kls);
    exit_scope(ps);

    ps->scope = saved_scope;
    ps->depth = saved_depth;
}

static void check_union_subtypes(Vector *vec, Vector *locations, ParserState *ps)
{
    // all subtypes in the union should be final class, primitive types or instance class
    Symbol *sym;
    TypeSpec *ts;
    vector_foreach(ts, vec) {
        if (!ts) continue;
        if (type_is_optional(ts) || type_is_valist(ts)) {
            Loc loc = vector_at_obj(locations, i__, Loc);
            kl_error(loc, "Union subtype cannot be an optional or va_list type");
            continue;
        }
        sym = get_symbol_by_id(ts->sym_id);
        if (!sym) {
            Loc loc = vector_at_obj(locations, i__, Loc);
            kl_error(loc, "Union subtype symbol not found");
        } else {
            if (sym->kind == SYM_INSTANCE) {
                Symbol *origin = ((InstanceSymbol *)sym)->origin;
                if (origin->kind != SYM_CLASS) {
                    Loc loc = vector_at_obj(locations, i__, Loc);
                    kl_error(loc, "Union subtype must be a final class");
                }
            } else if (sym->kind != SYM_CLASS) {
                Loc loc = vector_at_obj(locations, i__, Loc);
                kl_error(loc, "Union subtype must be a class");
            }
        }
    }
}

TypeSpec *resolve_type(ParserState *ps, TypeSpec *_ts)
{
    if (!_ts) return NULL;

    if (_ts->kind == TYPE_UNION) {
        ASSERT(_ts->type_id < 0);
        TypeSpec *arg;
        Vector *vec = vector_create_ptr();
        Vector locations;
        vector_init(&locations, sizeof(Loc));
        vector_foreach(arg, _ts->union_type.args) {
            if (!arg) continue;
            vector_push_back(&locations, &arg->loc);
            TypeSpec *ret = resolve_type(ps, arg);
            vector_push_back(vec, &ret);
        }
        vector_destroy(_ts->union_type.args);
        _ts->union_type.args = NULL;
        type_spec_free(_ts);
        check_union_subtypes(vec, &locations, ps);
        vector_fini(&locations);
        return union_type_spec_intern(vec);
    }

    if (_ts->kind == TYPE_OPTIONAL) {
        if (_ts->type_id >= 0) {
            return _ts;
        }

        TypeSpec *ret = resolve_type(ps, _ts->opt.src);
        _ts->opt.src = NULL;
        type_spec_free(_ts);
        return optional_type_spec_intern(ret);
    }

    if (_ts->kind == TYPE_VA_LIST) {
        if (_ts->type_id >= 0) {
            return _ts;
        }

        TypeSpec *ret = resolve_type(ps, _ts->va_list.src);
        _ts->va_list.src = NULL;
        type_spec_free(_ts);
        return va_list_type_spec_intern(ret);
    }

    if (_ts->kind == TYPE_PROTO) {
        if (_ts->type_id >= 0) return _ts;

        Vector *args = vector_create_ptr();
        TypeSpec *arg;
        vector_foreach(arg, _ts->proto_type.args) {
            if (!arg) continue;
            TypeSpec *arg_ts = resolve_type(ps, arg);
            vector_push_back(args, &arg_ts);
        }

        TypeSpec *ret_ts = resolve_type(ps, _ts->proto_type.ret);
        vector_destroy(_ts->proto_type.args);
        _ts->proto_type.args = NULL;
        _ts->proto_type.ret = NULL;
        type_spec_free(_ts);
        return func_type_spec_intern(args, ret_ts);
    }

    if (_ts->kind != TYPE_UNRESOLVED) return _ts;

    // parse arguments by bottom-to-up method
    int open = 0;
    Vector *tp_args = NULL;
    if (vector_size(_ts->unresolved.args) > 0) {
        tp_args = vector_create_ptr();
        TypeSpec *ts;
        TypeSpec *ret;
        vector_foreach(ts, _ts->unresolved.args) {
            if (!ts) continue;
            ++ps->tp_flag;
            ret = resolve_type(ps, ts);
            --ps->tp_flag;
            if (ret->kind == TYPE_GENERIC_VAR) open = 1;
            vector_push_back(tp_args, &ret);
        }
        vector_clear(_ts->unresolved.args);
    }

    Symbol *sym = find_type_symbol(ps, &_ts->unresolved.pkg, &_ts->unresolved.name);
    if (!sym) {
        kl_error(_ts->loc, "'%s' is not found", _ts->unresolved.name.name);
        vector_destroy(tp_args);
        type_spec_free(_ts);
        return NULL;
    }

    if (sym->kind == SYM_TYPE_PARAM) {
        log_info("symbol '%s' is a type parameter", _ts->unresolved.name.name);
        if (tp_args != NULL) {
            kl_error(_ts->loc, "'%s' is a type parameter, not a generic type",
                     _ts->unresolved.name.name);
            vector_destroy(tp_args);
            type_spec_free(_ts);
            return NULL;
        }
        log_info("resolve type-parameter '%s'", _ts->unresolved.name.name);
        TypeParamSymbol *tp_sym = (TypeParamSymbol *)sym;
        TypeSpec *ret = tp_sym->ts;
        if (ret == NULL) {
            if (tp_sym->which == TP_INFER) {
                log_info("type parameter '%s' is inferred", tp_sym->name);
            } else if (tp_sym->which == TP_CONST) {
                log_info("type parameter '%s' is const", tp_sym->name);
            } else {
                ASSERT(tp_sym->which == TP_NORMAL);
                log_info("type parameter '%s' is normal", tp_sym->name);
            }
            ret =
                generic_var_type_spec(tp_sym->name, tp_sym->index, tp_sym->id, tp_sym->owner->name);
        }
        type_spec_free(_ts);
        vector_destroy(tp_args);
        log_type_spec(ret);
        return ret;

    } else if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        KlassSymbol *kls_sym = (KlassSymbol *)sym;
        tp_args = fill_tp_defaults(&kls_sym->tps, tp_args, ps, sym);
        if (vector_size(&kls_sym->tps) != vector_size(tp_args)) {
            if (strcmp(sym->name, "tuple")) {
                // don't check tuple type paramaters
                kl_error(_ts->loc,
                         "Type argument mismatch: '%s' expects %d argument(s), "
                         "but %d were "
                         "provided",
                         _ts->unresolved.name.name, vector_size(&kls_sym->tps),
                         vector_size(tp_args));
                vector_destroy(tp_args);
                type_spec_free(_ts);
                return NULL;
            }
        }

        if (!ps->tp_flag) {
            if (sym->status == SYM_UNRESOLVED) {
                log_info("symbol '%s' is not resolved yet, try to resolve it NOW", kls_sym->name);
                if (sym->ps) {
                    ParserState *_ps = sym->ps;
                    if (ps != _ps) {
                        log_info("resolve symbol '%s' in '%s'", kls_sym->name, _ps->filename);
                        parse_klass_meta_in_file(_ps, (KlassDeclStmt *)sym->arg);
                    } else {
                        log_info("currently resolving symbol '%s' in '%s'", kls_sym->name,
                                 ps->filename);
                        parse_klass_meta(ps, sym->arg);
                    }
                } else {
                    UNREACHABLE();
                }
            } else if (sym->status == SYM_RESOLVING) {
                kl_error(_ts->loc, "circular dependency detected when resolving '%s'",
                         kls_sym->name);
                vector_destroy(tp_args);
                type_spec_free(_ts);
                return NULL;
            } else {
                log_info("symbol '%s' is already resolved", kls_sym->name);
                // do nothing
            }
        }

        if (open) {
            // open generic_ref type
            log_info("resolve open generic_ref type '%s'", _ts->unresolved.name.name);

            InstanceSymbol *inst_sym = find_or_add_instance(ps->pm->stbl, sym, tp_args, ps->pm);
            vector_destroy(tp_args);
            if (!inst_sym) {
                kl_error(_ts->loc, "failed to get instance for generic_ref type");
                type_spec_free(_ts);
                return NULL;
            }
            TypeSpec *ret = inst_sym->instance_ts;
            type_spec_free(_ts);
            log_type_spec(ret);
            return ret;
        }

        log_info("resolve closed generic_ref type '%s'", _ts->unresolved.name.name);

        // closed generic_ref type
        if (vector_empty(tp_args)) {
            log_info("resolve type '%s' without type-args", _ts->unresolved.name.name);
            TypeSpec *ret = kls_sym->instance_ts;
            type_spec_free(_ts);
            vector_destroy(tp_args);
            log_type_spec(ret);
            return ret;
        } else {
            // all args are concrete types and create instance symbol
            log_info("resolve type '%s' with type-args", _ts->unresolved.name.name);
            InstanceSymbol *inst_sym = find_or_add_instance(ps->pm->stbl, sym, tp_args, ps->pm);
            vector_destroy(tp_args);
            if (!inst_sym) {
                kl_error(_ts->loc, "failed to get instance for generic_ref type");
                type_spec_free(_ts);
                return NULL;
            }
            TypeSpec *ret = inst_sym->instance_ts;
            type_spec_free(_ts);
            log_type_spec(ret);
            return ret;
        }
    } else if (sym->kind == SYM_ENUM) {
        if (tp_args != NULL) {
            kl_error(_ts->loc, "'%s' is an enum, not a generic type", _ts->unresolved.name.name);
            vector_destroy(tp_args);
            type_spec_free(_ts);
            return NULL;
        }
        TypeSpec *ret = sym->ts;
        type_spec_free(_ts);
        return ret;
    } else if (sym->kind == SYM_TYPE_ALIAS) {
        if (tp_args != NULL) {
            kl_error(_ts->loc, "'%s' is not a generic type", _ts->unresolved.name.name);
            vector_destroy(tp_args);
            type_spec_free(_ts);
            return NULL;
        }

        if (sym->status == SYM_RESOLVING) {
            kl_error(_ts->loc, "circular type alias '%s'", sym->name);
            type_spec_free(_ts);
            return NULL;
        }

        sym->status = SYM_RESOLVING;
        TypeSpec *ret = resolve_type(ps, sym->ts);
        sym->ts = ret;
        sym->status = SYM_RESOLVED;
        if (!ret) {
            type_spec_free(_ts);
            return NULL;
        }

        type_spec_free(_ts);
        return ret;
    } else if (sym->kind == SYM_FUNC || sym->kind == SYM_VAR || sym->kind == SYM_SHADOW_VAR ||
               sym->kind == SYM_PACKAGE) {
        kl_error(_ts->loc, "'%s' is not a type", _ts->unresolved.name.name);
        vector_destroy(tp_args);
        type_spec_free(_ts);
        return NULL;
    } else {
        UNREACHABLE();
    }
}

// check arg is satified by up-bounds.
int check_type_constraints(Vector *bounds, TypeSpec *arg)
{
    // no up-bounds
    if (!bounds || vector_size(bounds) == 0) return 1;

    for (int i = 0; i < vector_size(bounds); i++) {
        TypeSpec *bound = vector_get(bounds, i);
        if (!type_spec_compatible(bound, arg)) {
            return 0;
        }
    }
    return 1;
}

/**
 * Performs semantic validation on a resolved TypeSpec.
 * @return 1 (true) if valid, 0 (false) if any constraint is violated.
 *
 * Responsibilities:
 * 1. Verify generic argument counts.
 * 2. Validate bounds/constraints (e.g., T : Animal).
 * 3. Recursively check nested types (e.g., List[Map[K, V]]).
 */
int check_type(ParserState *ps, TypeSpec *type)
{
    if (!type) return 1;

    if (type->checked) return 1;

    if (type->kind == TYPE_UNION) {
        ASSERT(type->type_id >= 0);
        TypeSpec *arg;
        vector_foreach(arg, type->union_type.args) {
            if (!arg) continue;
            if (!check_type(ps, arg)) return 0;
        }
        return 1;
    }

    // Only TYPE_GENERIC_REF requires complex validation of its arguments.
    if (type->kind != TYPE_GENERIC_REF) {
        type->checked = 1;
        return 1;
    }

    // 1. Get the original symbol definition (e.g., the template for Foo[T])
    KlassSymbol *sym = get_symbol_by_id(type->sym_id);
    if (!sym) {
        UNREACHABLE();
        return 0; // Should not happen if resolve_type passed
    }

    if (sym->kind != SYM_CLASS && sym->kind != SYM_TRAIT) {
        // should not happen
        UNREACHABLE();
        return 0;
    }

    Vector *tps = &sym->tps;
    int arg_count = vector_size(type->generic_ref.args);
    if (vector_size(tps) != arg_count) {
        kl_error(type->loc,
                 "Type argument count mismatch: '%s' expects %d argument(s), "
                 "but %d were "
                 "provided",
                 sym->name, vector_size(tps), arg_count);
        return 0;
    }

    // 2. Validate each generic argument against its defined constraints
    for (int i = 0; i < arg_count; i++) {
        TypeSpec *arg = vector_get(type->generic_ref.args, i);

        // Get the required bounds for the i-th parameter (e.g., [Animal,
        // Serializable])
        TypeParamSymbol *tp_sym = vector_get(tps, i);
        Vector *bounds = &tp_sym->bound;

        if (bounds && vector_size(bounds) > 0) {
            // Check if the provided 'arg' satisfies all upper bounds.
            // Since this is a constraint check, we use is_type_compatible.
            if (!check_type_constraints(bounds, arg)) {
                kl_error(arg->loc,
                         "Type constraint violation: argument #%d does not "
                         "satisfy bounds",
                         i + 1);
                return 0;
            }
        }

        // 3. Core: Recursively validate the argument itself (for nested
        // generics) This ensures Map[String, List[InvalidType]] is caught.
        if (!check_type(ps, arg)) {
            return 0;
        }
    }

    type->checked = 1;
    return 1;
}

static int parse_flags(PrefixFlags *flags)
{
    int f = 0;

    if (flags->pub.flag) f |= SYM_FLAGS_PUBLIC;
    if (flags->st.flag) f |= SYM_FLAGS_STATIC;

    return f;
}

static Symbol *_add_field(ParserState *ps, HashMap *stbl, VarDeclStmt *var)
{
    Ident *id = &var->id;
    Symbol *sym;

    int flags = parse_flags(&var->flags);
    if (var->which == VAR_DECL_VAR) flags |= SYM_FLAGS_MUTABLE;
    if (var->which == VAR_DECL_CONST) flags |= SYM_FLAGS_CONST;

    sym = stbl_add_var(stbl, id->name, NULL, flags);

    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    var->sym = sym;
    sym->loc = id->loc;
    ((VarSymbol *)sym)->scope = VAR_SCOPE_FIELD;
    return sym;
}

static Symbol *_add_local(ParserState *ps, HashMap *stbl, VarDeclStmt *var)
{
    Ident *id = &var->id;
    Symbol *sym;

    int flags = parse_flags(&var->flags);
    if (var->which == VAR_DECL_VAR) flags |= SYM_FLAGS_MUTABLE;
    if (var->which == VAR_DECL_CONST) flags |= SYM_FLAGS_CONST;

    sym = stbl_add_var(stbl, id->name, var->type, flags);

    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    var->sym = sym;
    ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
    return sym;
}

static void check_type_in_first_chain(ParserState *ps, TypeSpec *src, TypeSpec *dst)
{
    if (src->kind != TYPE_KLASS || dst->kind != TYPE_KLASS) return;

    KlassSymbol *src_sym = get_symbol_by_id(src->sym_id);
    KlassSymbol *dst_sym = get_symbol_by_id(dst->sym_id);

    int index = 0;
    TypeSpec *ts;
    vector_foreach(ts, &src_sym->bases) {
        if (!ts) continue;
        if (type_spec_compatible(dst, ts)) {
            log_info("variable base type matched at index %d:", index);
            log_type_spec(ts);
        }
        index++;
    }
}

static void parse_var_decl(ParserState *ps, Stmt *stmt)
{
    VarDeclStmt *var = (VarDeclStmt *)stmt;
    Ident *id = &var->id;
    TypeSpec *ts = var->type;
    Expr *exp = var->exp;

    /*
     * If var is global, it is already existed.
     * If var is local, it needs to be added into symbol table.
     */
    if (var->where != VAR_GLOBAL && var->where != VAR_FIELD) {
        ParserScope *sc = ps->scope;
        if (!_add_local(ps, sc->stbl, var)) return;
    }

    VarSymbol *sym = (VarSymbol *)var->sym;
    ASSERT(sym);

    log_info("parse variable declaration '%s'", id->name);

    if (sym->status != SYM_UNRESOLVED) {
        log_info("variable '%s' is resolving or resolved.", sym->name);
        return;
    }

    sym->status = SYM_RESOLVING;

    if (ts) {
        ts = resolve_type(ps, ts);
        if (!check_type(ps, ts)) return;
        var->type = ts;
        sym->ts = ts;
    }

    if (!exp) {
        if (!ts) {
            kl_error(id->loc, "variable '%s' needs a type or an initializer", id->name);
            sym->status = SYM_RESOLVED;
            return;
        }

        ((VarSymbol *)var->sym)->ts = ts;
        log_info("variable '%s' type set as:", id->name);
        log_type_spec(ts);
        sym->status = SYM_RESOLVED;
        return;
    }

    exp->ctx = EXPR_CTX_LOAD;
    exp->expected = ts;
    parser_visit_expr(ps, exp);
    if (!exp->ts) {
        /* the initializer error is reported, uses of the variable are not a circular reference */
        sym->status = SYM_RESOLVED;
        return;
    }

    if (exp->kind == EXPR_LITERAL_KIND) {
        Literal *lit = expr_to_literal(exp);
        sym->lit = lit;
        /* a bytes const is no longer supported: bytes is a mutable runtime object */
        if (var->which == VAR_DECL_CONST && lit->which == LIT_BYTES) {
            kl_error(exp->loc, "a const bytes is not supported.");
            sym->flags &= ~SYM_FLAGS_CONST;
            sym->lit = NULL;
            sym->status = SYM_RESOLVED;
            return;
        }
    } else if (var->which == VAR_DECL_CONST) {
        /* a non-literal const initializer must fold to a literal at compile time
         * (whitelisted unary/binary operations over constant operands) */
        Literal *lit = const_eval(ps, exp, ts);
        if (!lit) {
            /* not a constant expression: the error is reported; drop const-ness so a
             * later reference does not hit ASSERT(lit != NULL) */
            sym->flags &= ~SYM_FLAGS_CONST;
            sym->status = SYM_RESOLVED;
            return;
        }
        sym->lit = lit;
        if (!ts) sym->ts = exp->ts;
        sym->status = SYM_RESOLVED;
        return;
    }

    if (!ts) {
        /* update symbol type */
        if (exp->ts->kind == TYPE_NO_TYPE) {
            kl_error(exp->loc, "expr has not value");
            sym->status = SYM_RESOLVED;
            return;
        }

        sym->ts = exp->ts;
        log_info("update symbol '%s' type as:", sym->name);
        log_type_spec(sym->ts);

        if (type_is_optional(sym->ts) && sym->lit && sym->lit->which == LIT_NONE) {
            // the literal is none, the subtype of optional is null, report error.
            kl_error(exp->loc, "cannot assign 'nil' to variable '%s' without explicit type",
                     sym->name);
        }
    } else if (check_int_to_enum(ps, id->loc, ts, exp->ts)) {
        // reported
    } else {
        if (!type_spec_compatible(ts, exp->ts)) {
            kl_error(id->loc, "Types of two sides are not matched.");
            printf("lhs:");
            print_type_spec(ts);
            printf(" =/= rhs:");
            print_type_spec(exp->ts);
            printf("\n");
        } else {
            log_info("variable '%s' type check passed.", id->name);
            log_info("  declared type:");
            log_type_spec(ts);
            log_info("  rhs type:");
            log_type_spec(exp->ts);
        }
    }

    sym->status = SYM_RESOLVED;
}

// `@intrinsic` funcs are compiler magic backed by runtime/C implementations
// (builtin dunders, `print_intern`): only the builtin system packages may use it.
static int is_allow_intrinsic_annotation(const char *pkg_path)
{
    return str_equal(pkg_path, "std/builtin") || str_equal(pkg_path, "std/prelude");
}

static void check_func_prefix(ParserState *ps, FuncDeclStmt *fn)
{
    PrefixFlags *flags = &fn->flags;

    Annotation *ann = &flags->ann;
    if (!ann->ident) return;

    if (str_equal(ann->ident, "intrinsic")) {
        if (!is_allow_intrinsic_annotation(ps->pm->pkg_path)) {
            kl_error(ann->id_loc,
                     "func '%s' with 'intrinsic' annotation can only be used in the "
                     "builtin package (current package '%s').",
                     fn->id.name, ps->pm->pkg_path);
        }

        if (!vector_empty(fn->body)) {
            kl_error(ann->id_loc, "func '%s' with 'intrinsic' annotation needs empty body.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "native")) {
        return;
    }

    if (str_equal(ann->ident, "noline")) {
        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'noline' annotation cannot have any type.",
                     fn->id.name);
        }

        if (ann->value) {
            kl_error(ann->id_loc, "func '%s' with 'noline' annotation cannot have any parameter.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "specialized")) {
        if (vector_empty(fn->tps)) {
            kl_error(ann->id_loc,
                     "func '%s' is not a generic function. The 'specialized' annotation only be "
                     "used for generic function.",
                     fn->id.name);
            return;
        }

        if (vector_empty(ann->types)) {
            kl_error(ann->id_loc,
                     "func '%s' with 'specialized' annotation needs at least one type.",
                     fn->id.name);
            return;
        }

        Vector *tp_args;
        vector_foreach(tp_args, ann->types) {
            if (vector_size(tp_args) != vector_size(fn->tps)) {
                kl_error(
                    ann->id_loc,
                    "func '%s' with 'specialized' annotation needs same number of types as type "
                    "parameters.",
                    fn->id.name);
                return;
            }
        }

        return;
    }

    if (str_equal(ann->ident, "test")) {
        if (!vector_empty(fn->tps)) {
            kl_error(fn->id.loc,
                     "func '%s' is a generic function. The 'test' annotation only be used for "
                     "non-generic function.",
                     fn->id.name);
        }

        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'test' annotation cannot have any type.",
                     fn->id.name);
        }

        if (ann->value) {
            kl_error(ann->id_loc, "func '%s' with 'test' annotation cannot have any parameter.",
                     fn->id.name);
        }

        if (!vector_empty(fn->args)) {
            kl_error(fn->id.loc, "func '%s' with 'test' annotation cannot have any argument.",
                     fn->id.name);
        }

        if (fn->ret) {
            kl_error(fn->id.loc, "func '%s' with 'test' annotation cannot have return type.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "should_panic")) {
        if (!vector_empty(fn->tps)) {
            kl_error(fn->id.loc,
                     "func '%s' is a generic function. The 'should_panic' annotation only be "
                     "used for "
                     "non-generic function.",
                     fn->id.name);
        }

        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'should_panic' annotation cannot have any type.",
                     fn->id.name);
        }

        if (!vector_empty(fn->args)) {
            kl_error(fn->id.loc,
                     "func '%s' with 'should_panic' annotation cannot have any argument.",
                     fn->id.name);
        }

        if (fn->ret) {
            kl_error(fn->id.loc,
                     "func '%s' with 'should_panic' annotation cannot have return type.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "skip")) {
        if (!vector_empty(fn->tps)) {
            kl_error(fn->id.loc,
                     "func '%s' is a generic function. The 'skip' annotation only be used for "
                     "non-generic function.",
                     fn->id.name);
        }

        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'skip' annotation cannot have any type.",
                     fn->id.name);
        }

        if (ann->value) {
            kl_error(ann->id_loc, "func '%s' with 'skip' annotation cannot have any parameter.",
                     fn->id.name);
        }

        if (!vector_empty(fn->args)) {
            kl_error(fn->id.loc, "func '%s' with 'skip' annotation cannot have any argument.",
                     fn->id.name);
        }

        if (fn->ret) {
            kl_error(fn->id.loc, "func '%s' with 'skip' annotation cannot have return type.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "bench")) {
        if (!vector_empty(fn->tps)) {
            kl_error(fn->id.loc,
                     "func '%s' is a generic function. The 'bench' annotation only be used for "
                     "non-generic function.",
                     fn->id.name);
        }

        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'bench' annotation cannot have any type.",
                     fn->id.name);
        }

        if (ann->value) {
            kl_error(ann->id_loc, "func '%s' with 'bench' annotation cannot have string parameter.",
                     fn->id.name);
        }

        if (!vector_empty(fn->args)) {
            kl_error(fn->id.loc, "func '%s' with 'bench' annotation cannot have any argument.",
                     fn->id.name);
        }

        if (fn->ret) {
            kl_error(fn->id.loc, "func '%s' with 'bench' annotation cannot have return type.",
                     fn->id.name);
        }

        // validate params: only 'warmup' and 'runs' are allowed, both must be int
        if (ann->params) {
            AnnotParam *param;
            vector_foreach(param, ann->params) {
                if (!str_equal(param->key, "warmup") && !str_equal(param->key, "runs")) {
                    kl_error(ann->id_loc,
                             "func '%s' with 'bench' annotation has unknown parameter '%s'. "
                             "Allowed parameters: 'warmup', 'runs'.",
                             fn->id.name, param->key);
                }
                if (param->which != ANNOT_PARAM_INT) {
                    kl_error(ann->id_loc,
                             "func '%s' with 'bench' annotation parameter '%s' must be an integer.",
                             fn->id.name, param->key);
                }
            }
        }

        return;
    }

    if (str_equal(ann->ident, "mock")) {
        if (!vector_empty(fn->tps)) {
            kl_error(fn->id.loc,
                     "func '%s' is a generic function. The 'mock' annotation only be used for "
                     "non-generic function.",
                     fn->id.name);
        }

        if (!vector_empty(ann->types)) {
            kl_error(ann->id_loc, "func '%s' with 'mock' annotation cannot have any type.",
                     fn->id.name);
        }

        if (!ann->value) {
            kl_error(ann->id_loc,
                     "func '%s' with 'mock' annotation needs a target string, e.g. "
                     "@mock(\"os.getenv\").",
                     fn->id.name);
        }

        if (vector_empty(fn->body)) {
            kl_error(ann->id_loc,
                     "func '%s' with 'mock' annotation needs a body as the stub implementation.",
                     fn->id.name);
        }

        return;
    }

    if (str_equal(ann->ident, "noesc")) {
        kl_error(ann->id_loc,
                 "'@noesc' on func '%s' must be combined with '@native' or '@intrinsic'.",
                 fn->id.name);
        return;
    }

    kl_error(ann->id_loc, "unknown annotation '%s'", ann->ident);
}

/*
 * Validate '@noesc(id1, id2, ...)' on a native/intrinsic function: each id must
 * name a declared parameter; a scalar parameter (int/uint/float/bool/enum) is passed
 * by value and cannot escape, so marking it is unnecessary -> warn and skip.
 * The surviving reference-typed parameter names are recorded on the symbol
 * for the escape analysis to consume (a native call only reads them).
 */
static void check_noesc_annotation(ParserState *ps, FuncDeclStmt *fn, FuncSymbol *fn_sym)
{
    Annotation *ann = &fn->flags.noesc;
    if (!ann->ident) return;

    if (!vector_empty(ann->types) || ann->value) {
        kl_error(ann->id_loc, "'@noesc' on func '%s' takes a parameter-name list only.",
                 fn->id.name);
        return;
    }

    if (vector_empty(ann->params)) {
        kl_error(ann->id_loc, "'@noesc' on func '%s' needs at least one parameter name.",
                 fn->id.name);
        return;
    }

    Vector *names = vector_create_ptr();
    AnnotParam *param;
    vector_foreach(param, ann->params) {
        if (param->which != ANNOT_PARAM_ID) {
            kl_error(ann->id_loc,
                     "'@noesc' on func '%s' expects parameter names, not key=value pairs.",
                     fn->id.name);
            continue;
        }

        ParamDecl *pd;
        ParamDecl *found = NULL;
        vector_foreach(pd, fn->args) {
            if (pd && str_equal(pd->id.name, param->key)) {
                found = pd;
                break;
            }
        }
        if (!found) {
            kl_error(ann->id_loc, "'@noesc' parameter '%s' is not a parameter of func '%s'.",
                     param->key, fn->id.name);
            continue;
        }

        TypeSpec *ts = found->type;
        if (ts && (type_is_int(ts) || type_is_uint(ts) || type_is_any_float(ts) ||
                   type_is_bool(ts) || type_is_enum(ts))) {
            kl_warn(ann->id_loc,
                    "'@noesc' on scalar parameter '%s' of func '%s' is unnecessary "
                    "and is ignored.",
                    param->key, fn->id.name);
            continue;
        }

        vector_push_back(names, &param->key);
    }

    if (!vector_empty(names)) {
        fn_sym->noesc_params = names;
    } else {
        vector_destroy(names);
    }
}

static void check_class_prefix(ParserState *ps, KlassDeclStmt *klass)
{
    PrefixFlags *flags = &klass->flags;

    Annotation *ann = &flags->ann;
    if (!ann->ident) return;

    if (str_equal(ann->ident, "specialized")) {
        // generic classes (and traits, which take no annotation) are not specialized, they
        // always use type erasure
        kl_warn(ann->id_loc,
                "'@specialized' on class '%s' is not supported and is ignored: generic classes "
                "use type erasure.",
                klass->id.name);
        ann->ident = NULL;
        return;
    }

    kl_error(ann->id_loc, "unknown annotation '%s'", ann->ident);
}

static int is_native_func(FuncDeclStmt *fn)
{
    Annotation *ann = &fn->flags.ann;
    if (ann->ident && !strcmp(ann->ident, "native")) return 1;
    /* '@specialized' + '@native': the native marker is normalized into ann2 */
    Annotation *ann2 = &fn->flags.ann2;
    return ann2->ident && !strcmp(ann2->ident, "native");
}

static int is_intrinsic_func(FuncDeclStmt *fn)
{
    Annotation *ann = &fn->flags.ann;
    return ann->ident && !strcmp(ann->ident, "intrinsic");
}

// only add function symbol and don't add parameters and return type.
static Symbol *_add_func(ParserState *ps, HashMap *stbl, FuncDeclStmt *fn, int toplevel)
{
    Ident *id = &fn->id;
    Symbol *sym;

    int flags = parse_flags(&fn->flags);

    sym = stbl_add_func(stbl, id->name, NULL, NULL, flags);

    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    sym->path = ps->pm->pkg_path;
    ASSERT(sym->path);
    sym->loc = id->loc;
    FuncSymbol *fn_sym = (FuncSymbol *)sym;

    // add tps
    TypeParamDecl *tp;
    vector_foreach(tp, fn->tps) {
        if (!tp) continue;
        TypeParamSymbol *tp_sym = stbl_add_type_param(sym->stbl, tp->id.name, sym);
        tp_sym->index = vector_size(&fn_sym->tps);
        if (tp->which == TP_DECL_INFER) {
            tp_sym->which = TP_INFER;
        } else {
            ASSERT(tp->which == TP_DECL_NORMAL);
            tp_sym->which = TP_NORMAL;
            tp_sym->dfl_ts = tp->dfl_ts;
        }
        vector_push_back(&fn_sym->tps, &tp_sym);
    }

    fn->sym = sym;

    if (!toplevel && has_specialized_meta((Stmt *)fn)) {
        // methods are not specialized; dropping the annotation lets every later stage ignore it
        kl_warn(fn->flags.ann.id_loc,
                "'@specialized' on method '%s' is not supported and is ignored: only top-level "
                "generic functions are specialized.",
                id->name);
        fn->flags.ann.ident = NULL;
    }

    check_func_prefix(ps, fn);
    check_noesc_annotation(ps, fn, fn_sym);

    /* Func backing flags, set here (before the @specialized cloning below) so the
       clones inherit them as well:
       - `@native`: backed by a native C impl resolved at load time (kl_get_native);
         SYM_FLAGS_NATIVE makes write_klc emit KLC_FLAGS_NATIVE so the loader binds
         the impl. A @native func may carry a koala body that runs when no native
         impl is found (SYM_FLAGS_NATIVE_BODY).
       - `@intrinsic` *method* (`!toplevel`): backed by a native impl but never
         carries a koala body, so it gets SYM_FLAGS_INTRINSIC; without it a method
         reached via itable/slot dispatch (e.g. an `Arithmetic[int]` trait value's
         `__add__`) executes `unreachable` and traps. A *top-level* `@intrinsic`
         func is never slot-dispatched, so it keeps its `unreachable` body. */
    if (is_native_func(fn)) {
        sym->flags |= SYM_FLAGS_NATIVE;
        if (!vector_empty(fn->body)) sym->flags |= SYM_FLAGS_NATIVE_BODY;
    } else if (!toplevel && is_intrinsic_func(fn)) {
        sym->flags |= SYM_FLAGS_INTRINSIC;
    }

    if (match_prefix(fn->flags.ann.ident, "test")) {
        // only functions with 'test' prefix get this annotation
        fn_sym->ann = fn->flags.ann.ident;
    }

    if (match_prefix(fn->flags.ann.ident, "should_panic")) {
        // only functions with 'should_panic' prefix get this annotation
        fn_sym->ann = fn->flags.ann.ident;
        fn_sym->ann_val = fn->flags.ann.value ? fn->flags.ann.value : "";
    }

    if (match_prefix(fn->flags.ann.ident, "skip")) {
        // only functions with 'skip' prefix get this annotation
        fn_sym->ann = fn->flags.ann.ident;
    }

    if (match_prefix(fn->flags.ann.ident, "bench")) {
        // only functions with 'bench' prefix get this annotation
        fn_sym->ann = fn->flags.ann.ident;
        fn_sym->ann_params = fn->flags.ann.params;
        fn->flags.ann.params = NULL;
    }

    if (match_prefix(fn->flags.ann.ident, "mock")) {
        // stub function that replaces the target func/method at link time in test mode
        fn_sym->ann = fn->flags.ann.ident;
        fn_sym->ann_val = fn->flags.ann.value ? fn->flags.ann.value : "";
    }

    if (!has_specialized_meta((Stmt *)fn)) return sym;

    // the annotation of a method is dropped above
    ASSERT(toplevel);
    Vector *tp_args_list = get_specialized_types_list((Stmt *)fn);
    add_specialized_func((FuncSymbol *)fn->sym, tp_args_list, ps);

    return sym;
}

// TODO: Don't remove unreachable statements, opt will handle it.
static void remove_unreachable(Vector *stmts, int from_index)
{
    int size = vector_size(stmts);
    for (int i = from_index; i < size; i++) {
        Stmt *stmt = vector_get(stmts, i);
        if (!stmt) continue;
        stmt_free(stmt);
        log_warn("remove unreachable statement at index %d", i);
    }
    vector_clear_to_end(stmts, from_index);
}

// panic() and unreachable() never return. They are ordinary native funcs,
// match the resolved symbols in 'std/builtin', not the names, a user-defined
// 'panic' may return.
static int is_noreturn_call(Expr *exp)
{
    if (!exp || exp->kind != EXPR_CALL_KIND) return 0;
    Expr *lhs = ((CallExpr *)exp)->lhs;
    if (!lhs) return 0;
    Symbol *sym = lhs->sym;
    if (!sym || sym->kind != SYM_FUNC) return 0;
    if (strcmp(sym->name, "panic") && strcmp(sym->name, "unreachable")) return 0;
    return !strcmp(sym->path, "std/builtin");
}

static int is_terminal(Stmt *stmt)
{
    if (!stmt) return 0;

    if (stmt->kind == STMT_RETURN_KIND) return 1;
    if (stmt->kind == STMT_BREAK_KIND) return 1;
    if (stmt->kind == STMT_CONTINUE_KIND) return 1;

    // panic() and unreachable() never return
    if (stmt->kind == STMT_EXPR_KIND && is_noreturn_call(((ExprStmt *)stmt)->exp)) return 1;

    if (stmt->kind == STMT_BLOCK_KIND) {
        BlockStmt *block = (BlockStmt *)stmt;
        return block->has_terminal;
    }

    return 0;
}

static void parse_block(ParserState *ps, Vector *stmts, int *has_terminal)
{
    int depth = 0;
    int index = 0;
    Stmt *s;
    vector_foreach(s, stmts) {
        if (!s) continue;

        parse_stmt(ps, s);

        if (ps->errors >= MAX_ERRORS) break;

        // this is only for 'Early Return' case
        ParserScope *sc = ps->scope;
        if (!vector_empty(&ps->shadows)) {
            log_trace(
                "scope-%d-'%s' has %d shadow variables, move them to "
                "shadow_scope(depth=%d).",
                sc->depth, sc->name, vector_size(&ps->shadows), depth);
            ParserScope *_sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "shadow_scope");
            depth++;
            ShadowVarSymbol *_sym;
            vector_foreach(_sym, &ps->shadows) {
                if (!_sym) continue;
                if (_sym->is_narrow) {
                    stbl_add_narrow_var(_sc->stbl, _sym->origin, _sym->ts);
                } else if (_sym->is_null) {
                    stbl_add_shadow_var(_sc->stbl, _sym->origin, 0);
                    log_trace("add shadow variable '%s' as non-null.", _sym->name);
                } else {
                    stbl_add_shadow_var(_sc->stbl, _sym->origin, 1);
                    log_trace("add shadow variable '%s' as null.", _sym->name);
                }
            }
            vector_clear(&ps->shadows);
        }

        index++;

        if (is_terminal(s)) {
            if (has_terminal) *has_terminal = 1;
            if (index < vector_size(stmts)) {
                log_trace("there are more statements after a terminal statement");
                // TODO: Don't remove unreachable statements, opt will handle it.
                remove_unreachable(stmts, index);
                goto exit;
            }
        }

        if (s->kind == STMT_BLOCK_KIND) {
            BlockStmt *b = (BlockStmt *)s;
            if (b->has_terminal) {
                if (has_terminal) *has_terminal = 1;
                if (index < vector_size(stmts)) {
                    log_trace(
                        "there are more statements after a block with a "
                        "terminal "
                        "statement");
                    // TODO: Don't remove unreachable statements, opt will handle it.
                    remove_unreachable(stmts, index);
                    goto exit;
                }
            }
        }
    }

exit:
    while (depth > 0) {
        exit_scope(ps);
        log_trace("exit shadow_scope(depth=%d) for early return handling.", depth);
        depth--;
    }
}

static void parse_single_expr_stmt(ParserState *ps, Stmt *stmt, FuncSymbol *fn)
{
    ASSERT(fn != NULL);
    TypeSpec *ret_ts = fn->ret;
    ASSERT(ret_ts);

    ExprStmt *s = (ExprStmt *)stmt;
    Expr *exp = s->exp;
    ASSERT(exp);

    exp->ctx = EXPR_CTX_LOAD;
    // the branches of an 'if' expression are checked against the return type, as for 'return'
    if (exp->kind == EXPR_IF_KIND && !type_is_no_type(ret_ts)) exp->expected = ret_ts;
    parser_visit_expr(ps, exp);

    TypeSpec *ts = exp->ts;
    // If the expr has no type, there must have error reported already.
    // Here needn't to check func's return type.
    if (!ts) return;

    log_info("parsed single expr stmt with type '%s'", ts->signature);

    if (type_is_no_type(ret_ts)) {
        log_info("func '%s' has no ret-type yet, setting it to '%s'", fn->name, ts->signature);
        fn->ret = ts;
        return;
    }

    // skip panic() / unreachable() call, no need to check return type
    if (is_noreturn_call(exp)) return;

    if (!type_spec_compatible(ret_ts, ts)) {
        kl_error(stmt->loc, "type of expr '%s' does not match func ret-type '%s'", ts->signature,
                 ret_ts->signature);
    }
}

static void parse_func_decl(ParserState *ps, Stmt *stmt)
{
    FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
    ParserScope *sc;

    FuncSymbol *sym = (FuncSymbol *)fn->sym;
    // (@native / @intrinsic backing flags are set in _add_func.)

    log_info("parse func '%s' body", sym->name);

    sc = enter_scope(ps, SCOPE_FUNC, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = (Symbol *)sym;

    int need_parse_block = 1;

    /* parse body */
    if (fn->is_expr_body) {
        // `= expr`: the value is returned
        Stmt *s = vector_at(fn->body, 0);
        parse_single_expr_stmt(ps, s, sym);
        need_parse_block = 0;
    }

    if (need_parse_block) parse_block(ps, fn->body, NULL);

    ASSERT(vector_empty(&ps->shadows));

    exit_scope(ps);
}

static void parse_expr(ParserState *ps, Stmt *stmt)
{
    ExprStmt *s = (ExprStmt *)stmt;
    Expr *exp = s->exp;
    if (exp) {
        exp->ctx = EXPR_CTX_LOAD;
        parser_visit_expr(ps, exp);
    }
}

static void parse_block_stmt(ParserState *ps, Stmt *stmt)
{
    BlockStmt *s = (BlockStmt *)stmt;
    enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "inner-block");
    parse_block(ps, s->stmts, &s->has_terminal);
    ASSERT(vector_empty(&ps->shadows));
    exit_scope(ps);
}

static void unwrap_optional(ParserState *ps, Expr *exp, Vector *shadows)
{
    if (!exp) return;

    Expr *e = exp;
    int negated = 0;

    while (e->kind == EXPR_UNARY_KIND) {
        UnaryExpr *unary = (UnaryExpr *)e;
        if (unary->op != UNARY_NOT) {
            // restore original expr
            e = exp;
            negated = 0;
            break;
        }
        negated = !negated;
        e = unary->exp;
    }

    if (!expr_is_binary(e)) return;

    BinaryExpr *bexp = (BinaryExpr *)e;
    BiOpKind op = bexp->op;

    if (op != BINARY_EQ && op != BINARY_NEQ) return;

    // `!(v == nil)` narrows like `v != nil`
    if (negated) op = (op == BINARY_EQ) ? BINARY_NEQ : BINARY_EQ;

    Expr *lhs = bexp->lhs;
    Expr *rhs = bexp->rhs;

    ParserScope *sc = ps->scope;
    Symbol *lhs_sym = lhs->sym;
    Symbol *rhs_sym = rhs->sym;
    Symbol *sym = NULL;

    if (lhs_sym && (lhs_sym->kind == SYM_VAR) && type_is_optional(lhs->ts) &&
        expr_is_literal_null(rhs)) {
        log_trace("lhs is var(optional) and rhs is null literal");
        if (op == BINARY_NEQ) {
            log_trace("'%s' is optional, add shadow variable to stbl", lhs_sym->name);
            log_type_spec(lhs->ts->opt.src);
            sym = stbl_add_shadow_var(sc->stbl, lhs->sym, 0);
        } else if (op == BINARY_EQ) {
            log_trace("'%s' is optional, add shadow variable(null) to stbl", lhs_sym->name);
            log_type_spec(lhs->ts);
            sym = stbl_add_shadow_var(sc->stbl, lhs->sym, 1);
        } else {
            UNREACHABLE();
        }
    } else if (expr_is_literal_null(lhs) && rhs_sym && (rhs_sym->kind == SYM_VAR) &&
               type_is_optional(rhs->ts)) {
        log_trace("lhs is null literal and rhs is var(optional)");
        if (op == BINARY_NEQ) {
            log_trace("'%s' is optional, add shadow variable to stbl", rhs_sym->name);
            log_type_spec(rhs->ts->opt.src);
            sym = stbl_add_shadow_var(sc->stbl, rhs->sym, 0);
        } else if (op == BINARY_EQ) {
            log_trace("'%s' is optional, add shadow variable(null) to stbl", rhs_sym->name);
            log_type_spec(rhs->ts);
            sym = stbl_add_shadow_var(sc->stbl, rhs->sym, 1);
        } else {
            UNREACHABLE();
        }
    } else {
        // do nothing
    }

    if (sym) {
        // for merging to parent-scope
        if (shadows) {
            log_trace("added shadow variable '%s' in scope '%s'(vector)", sym->name, sc->name);
            vector_push_back(shadows, &sym);
        }
    }
}

// Narrow the type of a variable by `x is T`, `!(x is T)`, `!!(x is T)`...
// Positive: narrowed in the current (if/while) block.
// Negated: narrowed in the opposite branch, kept as a detached symbol in 'shadows'.
static void unwrap_is_as(ParserState *ps, Expr *exp, Vector *shadows)
{
    if (!exp) return;

    Expr *e = exp;
    int negated = 0;
    while (e->kind == EXPR_UNARY_KIND && ((UnaryExpr *)e)->op == UNARY_NOT) {
        negated = !negated;
        e = ((UnaryExpr *)e)->exp;
    }

    if (e->kind != EXPR_IS_KIND) return;

    IsExpr *is = (IsExpr *)e;
    if (is->result != RUNTIME_CHECK || !is->target_ts) return;

    Symbol *sym = is->exp->sym;
    if (!sym || sym->kind != SYM_VAR) return;

    ParserScope *sc = ps->scope;
    Symbol *narrow;
    if (negated) {
        if (!shadows) return;
        narrow = stbl_add_narrow_var(NULL, sym, is->target_ts);
        ((ShadowVarSymbol *)narrow)->narrow_negated = 1;
    } else {
        narrow = stbl_add_narrow_var(sc->stbl, sym, is->target_ts);
    }
    if (!narrow) return;

    log_trace("'%s' is narrowed to '%s'(%s) in scope '%s'", sym->name, is->target_ts->signature,
              negated ? "negated" : "positive", sc->name);
    if (shadows) vector_push_back(shadows, &narrow);
}

// Narrow the variables of an 'if' condition in the current (then) scope; the shadows are kept
// in 'shadows' for the else branch.
void unwrap_for_if(ParserState *ps, Expr *exp, Vector *shadows)
{
    unwrap_optional(ps, exp, shadows);
    unwrap_is_as(ps, exp, shadows);
}

// The else branch of an 'if': add to the current scope the opposite of the then branch's
// shadows ('v == nil' gives a non-null 'v', a negated 'is' narrows), then release the vector.
void inherit_if_shadows(ParserState *ps, Vector *shadows)
{
    if (vector_empty(shadows)) {
        log_trace("no shadow vars in if-block to inherit");
        return;
    }

    ParserScope *sc = ps->scope;
    log_trace("inherit shadow vars from if-block to else-block");
    ShadowVarSymbol *sym;
    vector_foreach(sym, shadows) {
        ASSERT(sym->kind == SYM_SHADOW_VAR);
        if (sym->is_narrow) {
            if (sym->narrow_negated) {
                stbl_add_narrow_var(sc->stbl, sym->origin, sym->ts);
            }
            continue;
        }
        stbl_add_shadow_var(sc->stbl, (Symbol *)sym->origin, !sym->is_null);
        log_trace("added shadow variable '%s'(%s) in scope '%s'", sym->name,
                  sym->is_null ? "null" : "non-null", sc->name);
    }
    // finalize vector only
    vector_fini(shadows);
}

static void parse_if_let(ParserState *ps, Stmt *stmt);

static void parse_if(ParserState *ps, Stmt *stmt)
{
    IfStmt *s = (IfStmt *)stmt;
    Expr *cond = s->cond;

    if (s->is_let_else) {
        // let-else: check 'v' is optional after visiting 'v == nil',
        // otherwise the user gets a confusing error on the generated '=='
        ASSERT(cond->kind == EXPR_BINARY_KIND);
        Expr *v = ((BinaryExpr *)cond)->lhs;
        ASSERT(v->kind == EXPR_ID_KIND);
        v->ctx = EXPR_CTX_LOAD;
        parser_visit_expr(ps, v);
        if (!v->ts) return;
        if (!type_is_optional(v->ts)) {
            BUF(buf);
            type_spec_print(v->ts, &buf);
            kl_error(v->loc, "'let-else' requires an optional value, but got '%s'.", BUF_STR(buf));
            FINI_BUF(buf);
            return;
        }
    }

    cond->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, cond);
    if (!cond->ts) return;

    if (cond->ts->kind != TYPE_BOOL) {
        kl_error(cond->loc, "if condition must be boolean type.");
    }

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, IF_BLOCK, "if-block");
    Vector shadows = VECTOR_INIT_PTR;
    unwrap_for_if(ps, cond, &shadows);
    int has_terminal = 0;
    parse_block(ps, s->block, &has_terminal);
    ASSERT(vector_empty(&ps->shadows));
    exit_scope(ps);

    if (s->_else) {
        sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "else-block");

        // inherit shadow vars from if-block
        inherit_if_shadows(ps, &shadows);

        ASSERT(s->_else->kind == STMT_BLOCK_KIND || s->_else->kind == STMT_IF_KIND ||
               s->_else->kind == STMT_IF_LET_KIND);

        if (s->_else->kind == STMT_BLOCK_KIND) {
            parse_block(ps, ((BlockStmt *)s->_else)->stmts, NULL);
        } else if (s->_else->kind == STMT_IF_KIND) {
            parse_if(ps, s->_else);
        } else {
            parse_if_let(ps, s->_else);
        }

        exit_scope(ps);
    } else {
        // no else block
        // only for 'Early Return' case
        /*
        func fn1() {
            let v int? = 0
            if v == null { return }
            v + 100
        }
        */
        log_trace("NO ELSE BLOCK");

        if (s->is_let_else && !has_terminal) {
            kl_error(stmt->loc,
                     "'let-else' block must exit the current scope (use return, break, continue, "
                     "panic or unreachable).");
            // error recovery: treat the block as exiting, so 'v' is still narrowed
            // and the following uses of 'v' don't report cascading errors
            has_terminal = 1;
        }

        if (!vector_empty(&shadows)) {
            if (has_terminal) {
                ParserScope *_sc = ps->scope;
                log_trace("if-block is terminal, saved shadows to parent scope(%s)", _sc->name);
                ShadowVarSymbol *sym;
                vector_foreach(sym, &shadows) {
                    if (sym->is_narrow && !sym->narrow_negated) continue;
                    log_trace("move shadow variable '%s' to parent scope", sym->name);
                    vector_push_back(&ps->shadows, &sym);
                }
                // finalize vector only
                vector_fini(&shadows);

            } else {
                log_trace(
                    "if-block does not have terminal, discard shadow vars from "
                    "if-block");
#ifndef NDEBUG
                Symbol *sym;
                vector_foreach(sym, &shadows) {
                    log_trace("discard shadow variable '%s'", sym->name);
                }
#endif
                // finalize vector only
                vector_fini(&shadows);
            }
        }
    }
}

// Resolve type has the specified method and return it if found.
// If the method is not found or is not a function, report an error and return NULL.
static FuncSymbol *resolve_method(ParserState *ps, TypeSpec *ts, char *name, Loc loc)
{
    Symbol *owner = get_type_symbol(ts, ps);
    if (!owner) {
        kl_error(loc, "type '%s' has no symbol", ts->signature);
        return NULL;
    }

    Symbol *method = NULL;

    if (owner->kind == SYM_INSTANCE) {
        InstanceSymbol *inst = (InstanceSymbol *)owner;
        method = get_instance_method(inst, name, ps);
    } else if (owner->kind == SYM_CLASS || owner->kind == SYM_TRAIT) {
        method = stbl_get(owner->stbl, name);
    }

    if (!method) {
        kl_error(loc, "type '%s' has no method '%s'", ts->signature, name);
        return NULL;
    }

    if (method->kind == SYM_INHERITED) {
        method = (Symbol *)((InheritedFunc *)method)->origin;
        ASSERT(method);
    }

    if (method->kind != SYM_FUNC) {
        kl_error(loc, "symbol '%s' is not a func in type '%s'", name, ts->signature);
        return NULL;
    }

    FuncSymbol *fn = (FuncSymbol *)method;

    // Check that all arguments of the method have default values.
    // ArgInfo *arg;
    // vector_foreach(arg, fn->params) {
    //     if (!arg->has_dfl_val) {
    //         kl_error(loc, "method '%s' requires argument '%s'", name, arg->name);
    //         return NULL;
    //     }
    // }

    return fn;
}

static int resolve_iterator_method(Expr *it, ParserState *ps)
{
    // Implement the logic to resolve iterator methods for the given iterable expression.
    // Return 1 if the iterator methods are successfully resolved, 0 otherwise.

    if (type_is_range(it->ts) || type_is_seq(it->ts)) {
        // skip range and sequence types as they are iterable
        return 0;
    }

    TypeSpec *it_ts = it->ts;

    if (!type_is_iterator(it_ts)) {
        FuncSymbol *iter = resolve_method(ps, it_ts, "iter", it->loc);
        if (!iter) return -1;
        it_ts = iter->ret;
    }

    if (!resolve_method(ps, it_ts, "has_next", it->loc) ||
        !resolve_method(ps, it_ts, "next_strict", it->loc)) {
        return -1;
    }

    return 0;
}

static void parse_for(ParserState *ps, Stmt *stmt)
{
    ForStmt *s = (ForStmt *)stmt;
    Vector *ids = s->ids;
    Expr *it = s->iterable;

    it->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, it);
    if (!it->ts) return;

    TypeSpec *elem_ts = NULL;

    if (type_is_tuple(it->ts) || type_is_valist(it->ts)) {
        // special handling for tuple unpacking
        Symbol *sym = get_type_symbol(it->ts, ps);
        ASSERT(sym->kind == SYM_INSTANCE);
        InstanceSymbol *inst_sym = (InstanceSymbol *)sym;
        ASSERT(str_equal(inst_sym->origin->name, "tuple"));
        elem_ts = sym->arg;
        ASSERT(elem_ts);
    } else {
        match_iter(it->ts, NULL, &elem_ts);
        if (!elem_ts) {
            kl_error(it->loc, "type '%s' is not iterable", it->ts->signature);
            return;
        }

        // Ensure that the iterable type has the necessary iterator methods before proceeding.
        if (resolve_iterator_method(it, ps)) return;
    }

    s->elem_ts = elem_ts;

    Vector locals;
    vector_init(&locals, sizeof(IdentType));

    if (vector_size(ids) > 1) {
        Symbol *elem_sym = get_symbol_by_id(elem_ts->sym_id);

        if (elem_sym->kind == SYM_INSTANCE) {
            InstanceSymbol *inst_sym = (InstanceSymbol *)elem_sym;
            Symbol *origin_sym = inst_sym->origin;
            if (str_equal(origin_sym->name, "tuple")) {
                // special handling for tuple unpacking
                if (vector_size(ids) != vector_size(inst_sym->tp_args)) {
                    kl_error(it->loc,
                             "num of vars in for does not match num of "
                             "elements in tuple");
                } else {
                    for (int i = 0; i < vector_size(ids); i++) {
                        Ident *id = vector_get_ptr(ids, i);
                        TypeSpec *ts = vector_get(inst_sym->tp_args, i);
                        IdentType id_type = { *id, ts };
                        vector_push_back(&locals, &id_type);
                    }
                }
                goto __do_for_body;
            }
        }

        kl_error(it->loc,
                 "iterable element type '%s' for '%s' is not tuple for multiple vars of "
                 "for loop",
                 type_spec_friendly_signature(elem_ts->signature),
                 type_spec_friendly_signature(it->ts->signature));
    } else {
        Ident *id = vector_get_ptr(ids, 0);
        IdentType id_type = { *id, elem_ts };
        vector_push_back(&locals, &id_type);
    }

__do_for_body:
    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, FOR_BLOCK, "for-block");

    IdentType *id_type;
    vector_foreach_ptr(id_type, &locals) {
        // '_' binds nothing, keep its position with an invalid sym id
        if (str_equal(id_type->id.name, "_")) {
            int no_sym = -1;
            vector_push_back(&s->sym_ids, &no_sym);
            continue;
        }
        Symbol *sym = stbl_add_var(sc->stbl, id_type->id.name, id_type->ts, SYM_FLAGS_MUTABLE);
        if (!sym) {
            kl_error(id_type->id.loc, "duplicate loop variable '%s'.", id_type->id.name);
            // keep its position like '_'
            int no_sym = -1;
            vector_push_back(&s->sym_ids, &no_sym);
            continue;
        }
        ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
        log_info("added loop variable '%s' with type '%s'", sym->name, id_type->ts->signature);
        vector_push_back(&s->sym_ids, &sym->id);
    }
    vector_fini(&locals);

    parse_block(ps, s->block, NULL);

    exit_scope(ps);
}

// 'ts' is an optional tuple '(T1, T2, ...)?'
static int is_optional_tuple(TypeSpec *ts)
{
    return type_is_optional(ts) && ts->opt.src && type_is_tuple(ts->opt.src);
}

static void parse_tuple_decl(ParserState *ps, Stmt *stmt)
{
    TupleDeclStmt *s = (TupleDeclStmt *)stmt;
    Vector *ids = s->ids;
    Expr *exp = s->exp;

    IdentType *it;
    vector_foreach_ptr(it, ids) {
        if (!it->ts) continue;
        it->ts = resolve_type(ps, it->ts);
        if (!check_type(ps, it->ts)) return;
    }

    // a tuple literal takes the given types as the expected types of its elements,
    // e.g. let (a int8, b int?) = (1, nil)
    if (exp->kind == EXPR_TUPLE_KIND) {
        Vector *elems = ((TupleExpr *)exp)->vec;
        if (vector_size(elems) == vector_size(ids)) {
            for (int i = 0; i < vector_size(ids); i++) {
                it = vector_get_ptr(ids, i);
                if (!it->ts) continue;
                Expr *e = vector_get(elems, i);
                e->expected = it->ts;
            }
        }
    }

    exp->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, exp);
    if (!exp->ts) return;

    // let (a, b) = t else { ... }: 't' is an optional tuple, it is destructured when it is
    // not nil, otherwise the else block runs and must exit
    TypeSpec *tuple_ts = exp->ts;
    if (s->else_block) {
        if (!type_is_optional(exp->ts)) {
            BUF(buf);
            type_spec_print(exp->ts, &buf);
            kl_error(exp->loc, "'let-else' requires an optional value, but got '%s'.",
                     BUF_STR(buf));
            FINI_BUF(buf);
            return;
        }
        tuple_ts = exp->ts->opt.src;

        // the names are not added yet, the block cannot use them
        enter_scope(ps, SCOPE_BLOCK, IF_BLOCK, "let-else-block");
        int has_terminal = 0;
        parse_block(ps, s->else_block, &has_terminal);
        ASSERT(vector_empty(&ps->shadows));
        exit_scope(ps);
        if (!has_terminal) {
            kl_error(stmt->loc,
                     "'let-else' block must exit the current scope (use return, break, continue, "
                     "panic or unreachable).");
        }
    }

    InstanceSymbol *inst_sym = NULL;
    if (tuple_ts && type_is_tuple(tuple_ts)) {
        Symbol *sym = get_symbol_by_id(tuple_ts->sym_id);
        if (sym && sym->kind == SYM_INSTANCE) inst_sym = (InstanceSymbol *)sym;
    }

    if (!inst_sym) {
        BUF(buf);
        type_spec_print(exp->ts, &buf);
        if (is_optional_tuple(exp->ts)) {
            // a plain 'let (a, b) = t' cannot take an optional tuple, let-else unwraps it
            kl_error(exp->loc,
                     "cannot destructure optional type '%s', use 'let (...) = t else { ... }'.",
                     BUF_STR(buf));
        } else {
            kl_error(exp->loc, "cannot destructure non-tuple type '%s'.", BUF_STR(buf));
        }
        FINI_BUF(buf);
        return;
    }

    int size = vector_size(inst_sym->tp_args);
    if (vector_size(ids) != size) {
        kl_error(exp->loc, "%d names cannot destructure a tuple of %d elements.", vector_size(ids),
                 size);
        return;
    }

    ParserScope *sc = ps->scope;
    int flags = (s->which == VAR_DECL_VAR) ? SYM_FLAGS_MUTABLE : 0;

    for (int i = 0; i < size; i++) {
        it = vector_get_ptr(ids, i);
        Ident *id = &it->id;
        int no_sym = -1;

        // '_' binds nothing, keep its position with an invalid sym id
        if (str_equal(id->name, "_")) {
            vector_push_back(&s->sym_ids, &no_sym);
            continue;
        }

        TypeSpec *elem_ts = vector_get(inst_sym->tp_args, i);
        TypeSpec *ts = elem_ts;
        if (it->ts) {
            // the given type is the type of the variable
            if (!type_spec_compatible(it->ts, elem_ts)) {
                BUF(lhs);
                BUF(rhs);
                type_spec_print(it->ts, &lhs);
                type_spec_print(elem_ts, &rhs);
                kl_error(id->loc, "variable '%s' of type '%s' cannot hold element of type '%s'.",
                         id->name, BUF_STR(lhs), BUF_STR(rhs));
                FINI_BUF(lhs);
                FINI_BUF(rhs);
                vector_push_back(&s->sym_ids, &no_sym);
                continue;
            }
            ts = it->ts;
        } else if (type_is_optional(elem_ts) && !elem_ts->opt.src) {
            // the element is 'nil', its type cannot be inferred
            kl_error(id->loc, "cannot assign 'nil' to variable '%s' without explicit type",
                     id->name);
            vector_push_back(&s->sym_ids, &no_sym);
            continue;
        }

        Symbol *sym = stbl_add_var(sc->stbl, id->name, ts, flags);
        if (!sym) {
            kl_error(id->loc, "redefinition of '%s'", id->name);
            vector_push_back(&s->sym_ids, &no_sym);
            continue;
        }

        ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
        sym->status = SYM_RESOLVED;
        log_info("added variable '%s' with type '%s'", sym->name, ts->signature);
        vector_push_back(&s->sym_ids, &sym->id);
    }
}

static void parse_if_let(ParserState *ps, Stmt *stmt)
{
    IfLetStmt *s = (IfLetStmt *)stmt;
    Ident *id = &s->id;
    Expr *cond = s->cond;

    cond->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, cond);
    if (!cond->ts) return;

    if (!type_is_optional(cond->ts)) {
        kl_error(cond->loc, "if-let condition must be optional type.");
    }

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, IF_LET_BLOCK, "if-let-block");
    Symbol *sym = stbl_add_var(sc->stbl, id->name, cond->ts->opt.src, 0);
    ASSERT(sym);
    ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
    s->sym = sym;

    parse_block(ps, s->block, NULL);
    ASSERT(vector_empty(&ps->shadows));

    exit_scope(ps);

    // desugar to if stmt with shadow variable
    /*
    if let v = opt {
        // body can use 'v' which is non-optional type
    }
    -->
    if opt != null {
        shadow var v = opt // v is non-null
        // body
    }
    else {
        // there is no 'v' in else body
    }
    */

    if (s->_else) {
        sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "else-block");
        ASSERT(s->_else->kind == STMT_BLOCK_KIND || s->_else->kind == STMT_IF_KIND ||
               s->_else->kind == STMT_IF_LET_KIND);

        if (s->_else->kind == STMT_BLOCK_KIND) {
            parse_block(ps, ((BlockStmt *)s->_else)->stmts, NULL);
        } else if (s->_else->kind == STMT_IF_KIND) {
            parse_if(ps, s->_else);
        } else {
            parse_if_let(ps, s->_else);
        }

        exit_scope(ps);
    }
}

static void parse_while(ParserState *ps, Stmt *stmt)
{
    WhileStmt *s = (WhileStmt *)stmt;
    Expr *cond = s->cond;

    if (cond != NULL) {
        cond->ctx = EXPR_CTX_LOAD;
        parser_visit_expr(ps, cond);
        if (!cond->ts) return;

        if (!type_is_bool(cond->ts)) {
            kl_error(cond->loc, "while condition must be boolean type.");
        }
    }

    enter_scope(ps, SCOPE_BLOCK, WHILE_BLOCK, "while-block");
    unwrap_for_if(ps, cond, NULL);
    parse_block(ps, s->block, NULL);
    ASSERT(vector_empty(&ps->shadows));
    exit_scope(ps);
}

static void parse_while_let(ParserState *ps, Stmt *stmt)
{
    WhileLetStmt *s = (WhileLetStmt *)stmt;
    Ident *id = &s->id;
    Expr *cond = s->cond;

    cond->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, cond);
    if (!cond->ts) return;

    if (!type_is_optional(cond->ts)) {
        kl_error(cond->loc, "while-let condition must be optional type.");
    }

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, WHILE_LET_BLOCK, "while-let-block");
    Symbol *sym = stbl_add_var(sc->stbl, id->name, cond->ts->opt.src, 0);
    ASSERT(sym);
    ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
    s->sym = sym;

    parse_block(ps, s->block, NULL);
    ASSERT(vector_empty(&ps->shadows));

    exit_scope(ps);
}

/* A compile-time constant seen in a case pattern, used for duplicate detection and
 * enum/bool exhaustiveness. */
typedef struct {
    int64_t val;
    Loc loc;
} SwitchConst;

/* Extract a compile-time integer value from a resolved case pattern expression: int/bool
 * literals, enum members, int/bool consts and negated int literals/consts. Returns 1 and
 * sets *out on success. */
static int switch_pattern_const(Expr *e, int64_t *out)
{
    if (!e) return 0;

    if (e->kind == EXPR_UNARY_KIND) {
        UnaryExpr *u = (UnaryExpr *)e;
        if (u->op != UNARY_NEG) return 0;
        int64_t v;
        if (!switch_pattern_const(u->exp, &v)) return 0;
        *out = -v;
        return 1;
    }

    if (e->kind == EXPR_LITERAL_KIND) {
        LitExpr *lit = (LitExpr *)e;
        if (lit->which == LIT_EXPR_INT) {
            *out = (int64_t)lit->ival;
            return 1;
        }
        if (lit->which == LIT_EXPR_BOOL) {
            *out = lit->bval;
            return 1;
        }
        return 0;
    }

    if (e->kind == EXPR_DOT_KIND && e->sym && e->sym->kind == SYM_ENUM) {
        DotExpr *dot = (DotExpr *)e;
        EnumMemberSym *item;
        vector_foreach_ptr(item, &((EnumSymbol *)e->sym)->members) {
            if (str_equal(item->name, dot->id.name)) {
                *out = item->val;
                return 1;
            }
        }
        return 0;
    }

    if (e->kind == EXPR_ID_KIND && e->sym && e->sym->kind == SYM_VAR &&
        (e->sym->flags & SYM_FLAGS_CONST)) {
        Literal *lit = ((VarSymbol *)e->sym)->lit;
        if (!lit) return 0;
        if (lit->which == LIT_INT) {
            *out = (int64_t)lit->ival;
            return 1;
        }
        if (lit->which == LIT_BOOL) {
            *out = lit->bval;
            return 1;
        }
        return 0;
    }

    return 0;
}

/* Does the subject type support '==' (an __eq__ method)? Mirrors parse_binary's lookup. */
static int switch_subject_has_eq(ParserState *ps, TypeSpec *ts)
{
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return 0;
    Symbol *fn = NULL;
    if (sym->kind == SYM_INSTANCE) {
        fn = get_instance_method((InstanceSymbol *)sym, "__eq__", ps);
    } else if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        fn = stbl_get(sym->stbl, "__eq__");
    }
    return fn && fn->kind == SYM_FUNC;
}

/* Type-check a `case expr` value pattern against the subject type. The pattern has been
 * visited with the subject type as its expected type (so int literals narrow to the subject
 * width and enum literals validate against the member values). Returns 1 on success. */
static int switch_check_value(ParserState *ps, TypeSpec *st, Expr *pe)
{
    TypeSpec *pt = pe->ts;
    Loc loc = pe->loc;

    if (type_is_enum(st)) {
        if (pt == st) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    if (type_is_bool(st)) {
        if (type_is_bool(pt)) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    if (type_is_int(st)) {
        if (type_is_int(pt)) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    if (type_is_uint(st)) {
        if (type_is_uint(pt)) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    if (type_is_float(st)) {
        if (type_is_float(pt)) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    if (type_is_str(st)) {
        if (type_is_str(pt)) return 1;
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }

    /* class / trait / any / union / generic_ref: a value pattern needs '==' */
    if (!switch_subject_has_eq(ps, st)) {
        kl_error(loc, "switch subject type '%s' does not support '==', use 'case is T'.",
                 st->signature);
        return 0;
    }
    if (!type_spec_compatible(st, pt)) {
        kl_error_incompatible_type(loc, st, pt);
        return 0;
    }
    return 1;
}

/*
 * switch subject { case ...: ... }
 * The subject is evaluated once. Each clause matches when any of its patterns matches; there
 * is no fallthrough. 'case _' is the default and must be the last clause, alone. break/continue
 * target the enclosing loop (find_loop_scope skips switch/case scopes). enum and bool subjects
 * are checked for exhaustiveness; a switch is terminal only when it is exhaustive and every
 * clause body is terminal.
 */
static void parse_switch(ParserState *ps, Stmt *stmt)
{
    SwitchStmt *s = (SwitchStmt *)stmt;
    Expr *subject = s->exp;

    subject->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, subject);
    if (!subject->ts) return;
    TypeSpec *st = subject->ts;

    int n = vector_size(s->clauses);
    if (n == 0) {
        kl_error(stmt->loc, "switch must have at least one 'case'.");
        return;
    }

    if (type_is_optional(st)) {
        kl_error(subject->loc, "switch subject cannot be optional type '%s'.", st->signature);
        return;
    }

    int supported = type_is_int(st) || type_is_uint(st) || type_is_enum(st) || type_is_bool(st) ||
                    type_is_str(st) || type_is_float(st) || type_is_klass(st) || type_is_any(st) ||
                    type_is_union(st) || type_is_generic_ref(st);
    if (!supported) {
        kl_error(subject->loc, "switch subject type '%s' is not supported.", st->signature);
        return;
    }

    enter_scope(ps, SCOPE_BLOCK, SWITCH_BLOCK, "switch-block");

    Vector consts;
    vector_init(&consts, sizeof(SwitchConst));
    int has_default = 0;
    int all_terminal = 1;

    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        if (!clause) continue;
        int np = vector_size(clause->patterns);

        /* wildcard ('case _') rules: alone, last, unique */
        int wild_count = 0;
        for (int j = 0; j < np; j++) {
            CasePattern *pat = vector_get(clause->patterns, j);
            if (pat && pat->kind == CASE_PAT_WILD) wild_count++;
        }
        if (wild_count > 0) {
            if (np != 1) {
                kl_error(clause->loc, "'case _' must be the only pattern of its clause.");
            }
            if (has_default) {
                kl_error(clause->loc, "duplicate 'case _'.");
            }
            if (i != n - 1) {
                kl_error(clause->loc, "'case _' must be the last clause.");
            }
            clause->is_default = 1;
            has_default = 1;
        } else if (has_default) {
            kl_error(clause->loc, "case after 'case _' is unreachable.");
        }

        ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, CASE_BLOCK, "case-block");

        for (int j = 0; j < np; j++) {
            CasePattern *pat = vector_get(clause->patterns, j);
            if (!pat || pat->kind == CASE_PAT_WILD) continue;

            if (pat->kind == CASE_PAT_IS) {
                if (parser_resolve_is_pattern(ps, subject, pat)) {
                    /* narrow a plain subject variable to T inside this case */
                    if (pat->result == RUNTIME_CHECK && subject->kind == EXPR_ID_KIND &&
                        subject->sym && subject->sym->kind == SYM_VAR) {
                        stbl_add_narrow_var(sc->stbl, subject->sym, pat->target_ts);
                    }
                }
                continue;
            }

            if (pat->kind == CASE_PAT_IN) {
                parser_check_contains_pattern(ps, subject, pat->exp, pat->loc);
                continue;
            }

            /* CASE_PAT_VALUE */
            Expr *pe = pat->exp;
            if (!pe) continue;
            pe->ctx = EXPR_CTX_LOAD;
            pe->expected = st;
            parser_visit_expr(ps, pe);
            if (!pe->ts) continue;
            if (!switch_check_value(ps, st, pe)) continue;

            int64_t cv;
            if (switch_pattern_const(pe, &cv)) {
                pat->has_const = 1;
                pat->const_val = cv;
                int dup = 0;
                SwitchConst *c;
                vector_foreach_ptr(c, &consts) {
                    if (c->val == cv) {
                        dup = 1;
                        kl_error(pe->loc, "duplicate case value '%lld'.", (long long)cv);
                        break;
                    }
                }
                if (!dup) {
                    SwitchConst nc = { cv, pe->loc };
                    vector_push_back(&consts, &nc);
                }
            }
        }

        int body_terminal = 0;
        parse_block(ps, clause->block, &body_terminal);
        clause->is_terminal = body_terminal;
        if (!body_terminal) all_terminal = 0;
        ASSERT(vector_empty(&ps->shadows));
        exit_scope(ps);
    }

    exit_scope(ps);

    /* exhaustiveness: a default covers everything; enum needs every member, bool both values */
    int exhaustive = has_default;
    if (!exhaustive && type_is_enum(st)) {
        EnumSymbol *es = (EnumSymbol *)get_symbol_by_id(st->sym_id);
        exhaustive = 1;
        EnumMemberSym *m;
        vector_foreach_ptr(m, &es->members) {
            int found = 0;
            SwitchConst *c;
            vector_foreach_ptr(c, &consts) {
                if (c->val == m->val) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                exhaustive = 0;
                break;
            }
        }
    } else if (!exhaustive && type_is_bool(st)) {
        int has0 = 0, has1 = 0;
        SwitchConst *c;
        vector_foreach_ptr(c, &consts) {
            if (c->val == 0) has0 = 1;
            if (c->val == 1) has1 = 1;
        }
        exhaustive = has0 && has1;
    } else if (!exhaustive && type_is_union(st)) {
        /* a union is exhaustive when every member is covered by an 'is T' pattern */
        Vector covered;
        vector_init_ptr(&covered);
        for (int i = 0; i < n; i++) {
            CaseClause *cl = vector_get(s->clauses, i);
            if (!cl) continue;
            CasePattern *p;
            vector_foreach(p, cl->patterns) {
                if (p && p->kind == CASE_PAT_IS && p->target_ts) {
                    vector_push_back(&covered, &p->target_ts);
                }
            }
        }
        exhaustive = 1;
        TypeSpec *member;
        vector_foreach(member, st->union_type.args) {
            if (!member) continue;
            int found = 0;
            TypeSpec *t;
            vector_foreach(t, &covered) {
                if (t == member || type_spec_compatible(member, t)) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                exhaustive = 0;
                break;
            }
        }
        vector_fini(&covered);
    }

    s->is_exhaustive = exhaustive;
    s->is_terminal = exhaustive && all_terminal;

    if (!exhaustive && (type_is_enum(st) || type_is_bool(st))) {
        kl_error(stmt->loc, "switch on %s is not exhaustive, add 'case _'.",
                 type_is_enum(st) ? "enum" : "bool");
    }

    vector_fini(&consts);
}

// The type conforms to std/builtin's Withable: the trait itself, or a class / trait having it
// in its linear order. A user trait of the same name is not the builtin one.
static int conforms_withable(ParserState *ps, TypeSpec *ts)
{
    Symbol *withable = stbl_get(ps->pm->builtin, "Withable");
    if (!withable || withable->kind != SYM_TRAIT) return 0;

    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return 0;
    // an instance of a generic class conforms as its origin does
    if (sym->kind == SYM_INSTANCE) sym = ((InstanceSymbol *)sym)->origin;
    if (sym == withable) return 1;
    if (sym->kind != SYM_CLASS && sym->kind != SYM_TRAIT) return 0;

    TypeSpec *base_ts;
    vector_foreach(base_ts, &((KlassSymbol *)sym)->lro) {
        if (!base_ts) continue;
        Symbol *base = get_symbol_by_id(base_ts->sym_id);
        if (base && base->kind == SYM_INSTANCE) base = ((InstanceSymbol *)base)->origin;
        if (base == withable) return 1;
    }
    return 0;
}

/*
with expr { ... }: 'expr' has type R, a variable 'r' is shadowed by itself in the block, any
other expression is bound to a hidden name
with v = expr { ... }: 'expr' has type R, 'v' is a new variable of type R bound to it

R conforms to Withable and must not be optional, use 'with let v = expr { ... }' for an
optional resource. Inside the block the name is immutable, '__exit__' is called on every exit.

with let v = expr { ... } else { ... }: 'expr' has type R?, 'v' has type R. For nil the else
block (if any) runs, '__enter__' and '__exit__' are not called and 'v' is not visible there.
*/
static void parse_with(ParserState *ps, Stmt *stmt)
{
    WithStmt *s = (WithStmt *)stmt;
    Ident *id = &s->id;
    int is_ref = s->is_ref;
    Expr *exp = s->exp;

    exp->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, exp);
    if (!exp->ts) return;

    // with expr { ... }: a variable name is shadowed by itself in the block, any other
    // expression, e.g. 'a.b' or 'f()', is bound to a hidden name no code can refer to
    char *name = id->name;
    if (is_ref && (exp->kind != EXPR_ID_KIND || !exp->sym || exp->sym->kind != SYM_VAR)) {
        name = "with.res";
    }

    TypeSpec *res_ts = exp->ts;
    if (s->is_let) {
        // with let v = expr: the resource is optional, 'v' is the unwrapped one, as in 'if let'
        if (!type_is_optional(res_ts)) {
            BUF(buf);
            type_spec_print(res_ts, &buf);
            kl_error(exp->loc,
                     "'with let' resource must be optional type, but got '%s', use 'with v = expr' "
                     "instead.",
                     BUF_STR(buf));
            FINI_BUF(buf);
            return;
        }
        res_ts = res_ts->opt.src;
    } else if (type_is_optional(res_ts)) {
        BUF(buf);
        type_spec_print(res_ts, &buf);
        kl_error(exp->loc, "'with' resource cannot be optional type '%s', use 'with let' instead.",
                 BUF_STR(buf));
        FINI_BUF(buf);
        return;
    }

    if (!conforms_withable(ps, res_ts)) {
        BUF(buf);
        type_spec_print(res_ts, &buf);
        kl_error(exp->loc, "type '%s' does not implement Withable", BUF_STR(buf));
        FINI_BUF(buf);
        return;
    }

    FuncSymbol *enter = resolve_method(ps, res_ts, "__enter__", exp->loc);
    if (!enter) return;
    FuncSymbol *exit = resolve_method(ps, res_ts, "__exit__", exp->loc);
    if (!exit) return;

    s->enter = (Symbol *)enter;
    s->exit = (Symbol *)exit;

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, WITH_BLOCK, "with-block");

    // the name is the resource itself and immutable in the block: 'with r' shadows 'r',
    // 'with v = expr' binds a new variable
    Symbol *sym = stbl_add_var(sc->stbl, name, res_ts, 0);
    ASSERT(sym);
    ((VarSymbol *)sym)->scope = VAR_SCOPE_LOCAL;
    sym->status = SYM_RESOLVED;
    s->sym = sym;

    parse_block(ps, s->block, NULL);
    ASSERT(vector_empty(&ps->shadows));

    exit_scope(ps);

    // with let: the else block runs for nil, it has no 'v' and no resource to exit
    if (s->else_block) {
        enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "with-else-block");
        parse_block(ps, s->else_block, NULL);
        ASSERT(vector_empty(&ps->shadows));
        exit_scope(ps);
    }
}

static TypeSpec *_get_class_self_type(KlassDeclStmt *kls)
{
    Vector *args = NULL;

    if (vector_size(kls->tps) > 0) {
        args = vector_create_ptr();
        TypeParamDecl *tp;
        vector_foreach(tp, kls->tps) {
            TypeIdent _id = { .name = tp->id.name };
            TypeSpec *arg = unresolved_type_spec(NULL, _id, NULL);
            vector_push_back(args, &arg);
        }
    }

    TypeIdent id = { .name = kls->id.name };

    TypeSpec *ts = unresolved_type_spec(NULL, id, args);
    return ts;
}

static void add_root_method(ParserState *ps, KlassDeclStmt *kls, Stmt *stmt)
{
    PrefixFlags *flags = &((FuncDeclStmt *)stmt)->flags;
    flags->ann.ident = "native";
    flags->pub.flag = 1;

    if (!kls->stmts) kls->stmts = vector_create_ptr();
    vector_push_back(kls->stmts, &stmt);

    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    Symbol *fn = _add_func(ps, sym->stbl, (FuncDeclStmt *)stmt, 0);
    if (!fn) return;
    fn->parent = sym;
    vector_push_back(sym->funcs, &fn);
}

static void try_to_add_root_methods(ParserState *ps, KlassDeclStmt *kls)
{
    if (kls->kind != STMT_CLASS_KIND) return;

    bool has_hash = false;
    bool has_fmt = false;
    Stmt *stmt;
    vector_foreach(stmt, kls->stmts) {
        if (!stmt) continue;
        if (stmt->kind == STMT_VAR_KIND) {
            VarDeclStmt *var_stmt = (VarDeclStmt *)stmt;
            // TODO: check var name is not __eq__, __ne__, hash and fmt
        } else if (stmt->kind == STMT_FUNC_KIND) {
            FuncDeclStmt *fn_stmt = (FuncDeclStmt *)stmt;
            if (str_equal(fn_stmt->id.name, "hash"))
                has_hash = true;
            else if (str_equal(fn_stmt->id.name, "fmt"))
                has_fmt = true;
        } else {
            UNREACHABLE();
        }
    }

    if (!has_hash) {
        Ident id = { .name = "hash" };
        TypeSpec *ret = int64_type_spec();
        Stmt *stmt = stmt_from_func_decl(id, NULL, ret, NULL);
        add_root_method(ps, kls, stmt);
        log_info("add hash for class '%s' automatically", kls->id.name);
    }

    if (!has_fmt) {
        Ident id = { .name = "fmt" };
        TypeSpec *arg_ts = klass_type_spec("std/builtin", "Formatter");
        Vector *_args = vector_create_ptr();
        Loc _loc = { 0 };
        Ident _name = { .name = "f" };
        ParamDecl *param = param_new(_loc, _name, arg_ts, NULL);
        vector_push_back(_args, &param);
        Stmt *stmt = stmt_from_func_decl(id, _args, NULL, NULL);
        add_root_method(ps, kls, stmt);
        log_info("add 'fmt' for class '%s' automatically", kls->id.name);
    }
}

/* `&&`, `||`, `!` are not overloadable: their methods belong to bool only. Another class or trait
 * defining one is reported, pointing to the bitwise method of the same operator character. */
static void check_logical_op_method(ParserState *ps, Symbol *kls, FuncDeclStmt *fn)
{
    static const struct {
        const char *name;
        const char *bit_name;
        const char *bit_op;
    } table[] = {
        { "__and__", "__bitand__", "&" },
        { "__or__", "__bitor__", "|" },
        { "__not__", "__bitnot__", "~" },
    };

    if (str_equal(kls->path, "std/builtin") && str_equal(kls->name, "bool")) return;

    for (int i = 0; i < COUNT_OF(table); i++) {
        if (str_equal(fn->id.name, table[i].name)) {
            kl_error(fn->id.loc,
                     "logical operator method '%s' can only be defined by bool; use '%s' for '%s'.",
                     table[i].name, table[i].bit_name, table[i].bit_op);
            return;
        }
    }
}

// only add klass/trait symbol and add tp, fields and methods
static Symbol *_add_klass(ParserState *ps, HashMap *stbl, KlassDeclStmt *kls, int is_trait)
{
    Ident *id = &kls->id;
    Symbol *sym;

    int flags = parse_flags(&kls->flags);

    sym = (Symbol *)stbl_add_klass(stbl, id->name, flags, is_trait);

    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    sym->path = ps->pm->pkg_path;
    KlassSymbol *kls_sym = (KlassSymbol *)sym;

    // add tps
    TypeParamDecl *tp;
    vector_foreach(tp, kls->tps) {
        if (!tp) continue;
        TypeParamSymbol *tp_sym = stbl_add_type_param(sym->stbl, tp->id.name, sym);
        tp_sym->index = vector_size(&kls_sym->tps);
        if (tp->which == TP_DECL_INFER) {
            tp_sym->which = TP_INFER;
        } else if (tp->which == TP_DECL_CONST) {
            tp_sym->which = TP_CONST;
            tp_sym->const_type = tp->const_type;
        } else {
            ASSERT(tp->which == TP_DECL_NORMAL);
            tp_sym->which = TP_NORMAL;
            tp_sym->dfl_ts = tp->dfl_ts;
        }
        vector_push_back(&kls_sym->tps, &tp_sym);
    }

    // add __init__ function for class, if there is not __init__ in class
    if (!is_trait) {
        int has_init = 0;

        Stmt *stmt;
        vector_foreach(stmt, kls->stmts) {
            if (!stmt) continue;
            if (stmt->kind == STMT_FUNC_KIND) {
                FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
                if (str_equal(fn->id.name, "__init__")) {
                    has_init = 1;
                    break;
                }
            }
        }

        if (!has_init) {
            log_info("add default __init__ for class '%s'", id->name);
            Ident id = { .name = "__init__", .loc = kls->id.loc };
            Stmt *init_fn = stmt_from_func_decl(id, NULL, NULL, NULL);
            if (kls->stmts == NULL) {
                kls->stmts = vector_create_ptr();
            }
            vector_push_back(kls->stmts, &init_fn);
        }
    }

    Stmt *stmt;
    vector_foreach(stmt, kls->stmts) {
        if (!stmt) continue;
        if (stmt->kind == STMT_VAR_KIND) {
            Symbol *var = _add_field(ps, sym->stbl, (VarDeclStmt *)stmt);
            if (var) vector_push_back(kls_sym->fields, &var);
        } else if (stmt->kind == STMT_FUNC_KIND) {
            check_logical_op_method(ps, sym, (FuncDeclStmt *)stmt);
            Symbol *fn = _add_func(ps, sym->stbl, (FuncDeclStmt *)stmt, 0);
            if (fn) {
                fn->parent = kls_sym;
                vector_push_back(kls_sym->funcs, &fn);

                if (str_equal(fn->name, "__init__")) {
                    kls_sym->__init__ = fn;
                }

                if (fn->flags & SYM_FLAGS_STATIC) {
                    vector_push_back(&ps->static_methods, &stmt);
                }
            }
        } else {
            UNREACHABLE();
        }
    }

    // add typespec to klass symbol
    kls_sym->instance_ts = kls->ts;
    ASSERT(kls->ts->sym_id < 0);
    kls->ts->sym_id = kls_sym->id;

    TypeSpec *ts = type_type_spec();
    kls_sym->ts = ts;

    kls->sym = sym;
    return sym;
}

static int parse_bound_or_base(ParserState *ps, TypeSpec *ts, Ident *id, char *name, int has_tp,
                               KlassDeclStmt *kls)
{
    if (!ts) return -1;

    if (ts->kind != TYPE_UNRESOLVED) {
        kl_error(ts->loc, "tp-bound/base type must be unresolved type");
        return -1;
    }

    Symbol *sym = find_type_symbol(ps, &ts->unresolved.pkg, &ts->unresolved.name);
    if (!sym) {
        kl_error(ts->loc, "tp-bound/base type symbol not found");
        return -1;
    }

    if (sym->kind != SYM_TRAIT) {
        kl_error(ts->loc, "bound/base '%s' is not trait, only trait can be used as bound/base",
                 sym->name);
        return -1;
    }

#if 0
    if (has_tp) {
        // only for base type, if class has type parameters, don't do the defaulting to Self rule
        // if parsing tp bound, the 'has_tp' always false.
        return 0;
    }
#endif

    // TODO:
#if 1
    if (vector_size(ts->unresolved.args) == 0) {
        // If a trait has exactly one type parameter and no concrete argument is provided,
        // treat the missing argument as the current type (`id`).
        // This is a language sugar rule for both:
        //   - tp bounds:      T : Equatable  -> T : Equatable[T]
        //   - base traits:    Foo : Equatable -> Foo : Equatable[Foo]
        // If the intended self type is different, it must be written explicitly.
        KlassSymbol *kls_sym = (KlassSymbol *)sym;
        if (vector_size(&kls_sym->tps) == 1) {
            log_info(
                "for '%s', trait '%s' omits its only one type argument, defaulting to Self('%s')",
                name, kls_sym->name, id->name);
            Vector *vec = vector_create_ptr();
            TypeSpec *_ts;
            if (kls) {
                _ts = _get_class_self_type(kls);
            } else {
                TypeIdent name = { id->name, id->loc };
                _ts = unresolved_type_spec(NULL, name, NULL);
            }
            vector_push_back(vec, &_ts);
            ts->unresolved.args = vec;
        }
    }
#endif

    return 0;
}

static void parse_type_params(ParserState *ps, Vector *tps, Symbol *sym)
{
    Vector *sym_tps = NULL;

    if (sym->kind == SYM_CLASS || sym->kind == SYM_TRAIT) {
        sym_tps = &((KlassSymbol *)sym)->tps;
    } else if (sym->kind == SYM_FUNC) {
        sym_tps = &((FuncSymbol *)sym)->tps;
    } else {
        UNREACHABLE();
    }

    // parse type parameter's bounds
    int index = 0;
    int seen_default = 0;
    TypeParamSymbol *tp_sym;

    TypeParamDecl *tp;
    vector_foreach(tp, tps) {
        if (!tp) continue;

        tp_sym = vector_get(sym_tps, index);
        index++;

        if (tp->which == TP_DECL_INFER) {
            if (seen_default) {
                kl_error(tp->id.loc,
                         "infer type parameter '%s' cannot follow a parameter with a default",
                         tp->id.name);
            }
            continue;
        }

        if (tp->which == TP_DECL_CONST) {
            TypeSpec *const_ts = resolve_type(ps, tp->const_type);
            if (!const_ts) continue;
            int r = check_type(ps, const_ts);
            if (!r) continue;
            tp_sym->const_type = const_ts;
            continue;
        }

        // defaults must be trailing: once one appears, the rest need one too
        if (seen_default && !tp->dfl_ts) {
            kl_error(tp->id.loc,
                     "type parameter '%s' without a default cannot follow one with a default",
                     tp->id.name);
        }
        if (tp->dfl_ts) seen_default = 1;

        // the unresolved default was stored at registration; only a resolved one is kept
        TypeSpec *dfl_decl = tp->dfl_ts;
        tp_sym->dfl_ts = NULL;

        if (!vector_empty(tp->bound)) {
            if (vector_size(tp->bound) > 1) {
                kl_error(tp->id.loc, "type parameter '%s' can only have one bound", tp->id.name);
                continue;
            }

            Vector *vec = &tp_sym->bound;
            TypeSpec *ts;
            vector_foreach(ts, tp->bound) {
                if (!ts) continue;
                int r = parse_bound_or_base(ps, ts, &tp->id, sym->name, 0, NULL);
                if (r) continue;
                ts = resolve_type(ps, ts);
                assert(ts);
                r = check_type(ps, ts);
                assert(r);
                vector_push_back(vec, &ts);
            }
        }

        if (!dfl_decl) continue;

        TypeSpec *dfl = resolve_type(ps, dfl_decl);
        if (!dfl) continue;
        if (!check_type(ps, dfl)) continue;

        // V1: the default is a closed type, it cannot reference type parameters
        if (!type_is_closed(dfl)) {
            kl_error(tp->loc, "default type of '%s' must not reference type parameters",
                     tp->id.name);
            continue;
        }

        if (!check_type_constraints(&tp_sym->bound, dfl)) {
            kl_error(tp->loc, "default type of '%s' does not satisfy its bound", tp->id.name);
            continue;
        }

        tp_sym->dfl_ts = dfl;
    }
}

static void parse_bases(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;

    /* parse base class and traits */
    if (vector_empty(kls->bases)) return;

    int has_tp = vector_size(&sym->tps) > 0;
    Vector *vec = &sym->bases;
    TypeSpec *ts;
    vector_foreach(ts, kls->bases) {
        if (!ts) continue;
        int r = parse_bound_or_base(ps, ts, &kls->id, sym->name, has_tp, kls);
        if (r) continue;
        TypeSpec *base_ts = resolve_type(ps, ts);
        if (!base_ts) continue;
        r = check_type(ps, base_ts);
        if (!r) continue;
        vector_push_back(vec, &base_ts);
    }
}

/*
 * Take the trait `name` the user declared out of the base list, so a class that names it
 * itself is not given a second copy:
 *
 *     class A : Printable & Hashable {}    // no 'Printable'/'Hashable' is added
 *
 * Only a bare name refers to the std/builtin trait, `pkg.Printable` is a different one.
 * Returns NULL when it is not declared.
 */
static TypeSpec *take_declared_base(KlassDeclStmt *kls, char *name)
{
    if (!kls->bases) return NULL;

    TypeSpec *ts;
    vector_foreach(ts, kls->bases) {
        if (!ts || ts->kind != TYPE_UNRESOLVED) continue;
        if (ts->unresolved.pkg.name) continue;
        if (!str_equal(ts->unresolved.name.name, name)) continue;

        TypeSpec *declared = NULL;
        vector_remove(kls->bases, i__, &declared);
        return declared;
    }

    return NULL;
}

/* add root contract traits (Hashable/Printable), see add_root_equatable() for Equatable */
static void add_root_traits(ParserState *ps, KlassDeclStmt *kls)
{
    if (kls->kind != STMT_CLASS_KIND) return;

    if (!kls->bases) kls->bases = vector_create_ptr();

    /*
     * A declared trait is re-used in place, so the bases keep the same order as when both are
     * added automatically: add_root_equatable() relies on the two root traits coming first and
     * compute_pip() walks the first base only.
     */
    TypeIdent name = { 0 };
    TypeSpec *ts;

    ts = take_declared_base(kls, "Hashable");
    if (!ts) {
        name.name = "Hashable";
        ts = unresolved_type_spec(NULL, name, NULL);
        log_info("add Hashable to class '%s' automatically", kls->id.name);
    }
    vector_push_front(kls->bases, &ts);

    ts = take_declared_base(kls, "Printable");
    if (!ts) {
        name.name = "Printable";
        ts = unresolved_type_spec(NULL, name, NULL);
        log_info("add Printable to class '%s' automatically", kls->id.name);
    }
    vector_push_front(kls->bases, &ts);
}

static KlassSymbol *_get_base_sym(TypeSpec *base_ts)
{
    Symbol *_sym = get_symbol_by_id(base_ts->sym_id);
    if (!_sym) {
        UNREACHABLE();
        return NULL;
    }

    KlassSymbol *base_sym = NULL;

    if (_sym->kind == SYM_TRAIT) {
        base_sym = (KlassSymbol *)_sym;
    } else if (_sym->kind == SYM_INSTANCE) {
        InstanceSymbol *inst_sym = (InstanceSymbol *)_sym;
        Symbol *origin_sym = inst_sym->origin;
        if (origin_sym->kind == SYM_TRAIT) {
            base_sym = (KlassSymbol *)origin_sym;
        } else {
            UNREACHABLE();
        }
    } else {
        UNREACHABLE();
    }

    return base_sym;
}

static int type_exists(Vector *vec, TypeSpec *ts)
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

/* compute primary inheritance path */
static void compute_pip(KlassSymbol *sym)
{
    Vector *pip = &sym->pip;
    if (vector_size(pip) > 0) return;

    TypeSpec *any_ts;

    TypeSpec *base_ts = vector_get(&sym->bases, 0);
    if (!base_ts) {
        any_ts = any_type_spec();
        if (!type_exists(pip, any_ts)) {
            vector_push_back(pip, &any_ts);
        }
        // add itself
        if (!type_exists(pip, sym->instance_ts)) {
            vector_push_back(pip, &sym->instance_ts);
        }
        return;
    }

    KlassSymbol *base_sym = _get_base_sym(base_ts);

    // compute base's pip first
    compute_pip(base_sym);

    any_ts = any_type_spec();
    if (!type_exists(pip, any_ts)) {
        vector_push_back(pip, &any_ts);
    }

    // inherit from base's pip
    TypeSpec *ts;
    vector_foreach(ts, &base_sym->pip) {
        if (!ts) continue;
        // skip any type in pip
        if (type_is_any(ts)) continue;

        if (!type_exists(pip, ts)) {
            vector_push_back(pip, &ts);
        }
    }

    // add itself
    if (!type_exists(pip, sym->instance_ts)) {
        vector_push_back(pip, &sym->instance_ts);
    }
}

static void compute_lro(KlassSymbol *sym)
{
    Vector *lro = &sym->lro;
    if (vector_size(lro) > 0) return;

    TypeSpec *base_ts;
    vector_foreach(base_ts, &sym->bases) {
        if (!base_ts) continue;

        KlassSymbol *base_sym = _get_base_sym(base_ts);

        // compute base's lro first
        compute_lro(base_sym);
    }

    TypeSpec *any_ts = any_type_spec();
    vector_push_back(lro, &any_ts);

    vector_foreach(base_ts, &sym->bases) {
        if (!base_ts) continue;

        KlassSymbol *base_sym = _get_base_sym(base_ts);

        // inherit from base's lro
        TypeSpec *ts;
        vector_foreach(ts, &base_sym->lro) {
            if (!ts) continue;

            // check duplication
            if (!type_exists(lro, ts)) {
                vector_push_back(lro, &ts);
            }
        }
    }

    // add self
    if (!type_exists(lro, sym->instance_ts)) {
        vector_push_back(lro, &sym->instance_ts);
    }
}

static void compute_scm(KlassSymbol *sym)
{
    Vector *scm = &sym->scm;
    if (vector_size(scm) > 0) return;

    TypeSpec *base_ts;
    vector_foreach(base_ts, &sym->lro) {
        if (!base_ts) continue;

        if (!type_exists(&sym->pip, base_ts)) {
            vector_push_back(scm, &base_ts);
        }
    }
}

#ifndef NOLOG
void print_vtbl_info(KlassSymbol *sym)
{
    printf("vtbl info for class/trait '%s':", sym->name);

    printf("\n  pip:");
    TypeSpec *ts;
    vector_foreach(ts, &sym->pip) {
        if (!ts) continue;
        if (i__ != 0) printf(" -> ");
        print_type_spec(ts);
    }

    printf("\n  lro:");
    vector_foreach(ts, &sym->lro) {
        if (!ts) continue;
        if (i__ != 0) printf(" -> ");
        print_type_spec(ts);
    }

    printf("\n  scm:");
    vector_foreach(ts, &sym->scm) {
        if (!ts) continue;
        if (i__ != 0) printf(" -> ");
        print_type_spec(ts);
    }
    printf("\n");
}
#else
#define print_vtbl_info(sym) \
    do { \
    } while (0)
#endif

static void compute_vtbl_info(KlassSymbol *sym)
{
    compute_pip(sym);
    compute_lro(sym);
    compute_scm(sym);
    print_vtbl_info(sym);
}

/*
 * Find the type argument of Equatable in the bases of a class, directly or through another trait:
 *
 *     class Age : Comparable[int] {}    // Comparable[int] : Equatable[int], so `int`
 *     class Score : Comparable {}       // Comparable[Score] : Equatable[Score], so `Score`
 */
static TypeSpec *find_equatable_arg(Vector *bases)
{
    TypeSpec *base_ts;
    vector_foreach(base_ts, bases) {
        if (!base_ts) continue;

        Symbol *base_sym = get_symbol_by_id(base_ts->sym_id);
        Vector *next_bases;
        if (base_sym->kind == SYM_INSTANCE) {
            InstanceSymbol *inst = (InstanceSymbol *)base_sym;
            Symbol *origin = inst->origin;
            if (origin->path && str_equal(origin->path, "std/builtin") &&
                str_equal(origin->name, "Equatable")) {
                return vector_get(inst->tp_args, 0);
            }
            next_bases = inst->bases;
        } else {
            next_bases = &((KlassSymbol *)base_sym)->bases;
        }

        if (!next_bases) continue;

        TypeSpec *found = find_equatable_arg(next_bases);
        if (found) return found;
    }

    return NULL;
}

/*
 * Add Equatable to a class that does not have it yet, directly or through another trait:
 *
 *     class Plain {}                                  // Equatable[Plain] is added
 *     class int8 : Comparable[int64] & ToString {}    // has Equatable[int64] from Comparable
 *
 * It goes after Printable and Hashable, so it comes before the declared traits in the lro.
 */
static void add_root_equatable(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    if (find_equatable_arg(&sym->bases)) return;

    TypeIdent name = { 0 };
    name.name = "Equatable";
    TypeSpec *ts = unresolved_type_spec(NULL, name, NULL);

    int has_tp = vector_size(&sym->tps) > 0;
    if (parse_bound_or_base(ps, ts, &kls->id, sym->name, has_tp, kls)) return;

    TypeSpec *base_ts = resolve_type(ps, ts);
    if (!base_ts || !check_type(ps, base_ts)) return;

    int root_traits = 2;
    vector_insert(&sym->bases, root_traits, &base_ts);
    log_info("add Equatable to class '%s' automatically", kls->id.name);
}

/*
 * Add the root contract traits of an enum: Printable, Hashable and Equatable[E], see
 * add_root_traits() and add_root_equatable() for the class counterparts.
 *
 * Unlike a class, an enum cannot declare a trait itself, so the same three are always added
 * and always in this order. There is no Comparable: an enum can only be tested for equality.
 *
 * The traits come from std/builtin directly instead of being looked up by name in the current
 * scope, so a user trait that shadows the name hides them from a class, but not from an enum.
 *
 * They are not written to the .klc file. Every enum implies exactly these, so an importer adds
 * them again in load_enums(): the instance_ts of a trait is interned by klass_type_spec(), so
 * both sides end up with the same pointer and type_spec_compatible() matches them directly.
 */
void enum_add_root_bases(EnumSymbol *sym, HashMap *stbl, ParserModule *pm)
{
    /* while std/builtin itself is compiled the traits may not be declared yet, it has no enum */
    HashMap *builtin = pm->builtin;
    if (!builtin) return;

    char *roots[] = { "Printable", "Hashable" };
    for (int i = 0; i < (int)(sizeof(roots) / sizeof(roots[0])); i++) {
        Symbol *trait = stbl_get(builtin, roots[i]);
        if (!trait || trait->kind != SYM_TRAIT) continue;

        TypeSpec *base_ts = ((KlassSymbol *)trait)->instance_ts;
        vector_push_back(&sym->bases, &base_ts);
        log_info("add %s to enum '%s' automatically", roots[i], sym->name);
    }

    Symbol *equatable = stbl_get(builtin, "Equatable");
    if (!equatable || equatable->kind != SYM_TRAIT) return;

    /* Equatable[E], E is the enum itself */
    Vector tp_args;
    vector_init_ptr(&tp_args);
    TypeSpec *self_ts = sym->ts;
    vector_push_back(&tp_args, &self_ts);
    InstanceSymbol *inst_sym = find_or_add_instance(stbl, equatable, &tp_args, pm);
    vector_fini(&tp_args);
    if (!inst_sym) return;

    TypeSpec *base_ts = inst_sym->instance_ts;
    vector_push_back(&sym->bases, &base_ts);
    log_info("add Equatable to enum '%s' automatically", sym->name);
}

static int klass_declares_func(KlassDeclStmt *kls, char *name)
{
    Stmt *stmt;
    vector_foreach(stmt, kls->stmts) {
        if (!stmt || stmt->kind != STMT_FUNC_KIND) continue;
        if (str_equal(((FuncDeclStmt *)stmt)->id.name, name)) return 1;
    }

    return 0;
}

static void add_root_eq_method(ParserState *ps, KlassDeclStmt *kls, char *name,
                               TypeSpec *equatable_arg)
{
    if (klass_declares_func(kls, name)) return;

    /* an unresolved type is resolved once, so each method has its own */
    TypeSpec *param_ts = equatable_arg;
    if (!param_ts) param_ts = _get_class_self_type(kls);

    Ident id = { .name = name };
    Vector *args = vector_create_ptr();
    Loc loc = { 0 };
    Ident param_name = { .name = "other" };
    ParamDecl *param = param_new(loc, param_name, param_ts, NULL);
    vector_push_back(args, &param);

    Stmt *stmt = stmt_from_func_decl(id, args, bool_type_spec(), NULL);
    add_root_method(ps, kls, stmt);
    log_info("add %s for class '%s' automatically", name, kls->id.name);
}

/*
 * Add the `__eq__` and `__ne__` a class does not declare. Their parameter is the type argument of
 * its Equatable, so they match the trait:
 *
 *     class Plain {}                    // __eq__(other Plain), __ne__(other Plain)
 *     class Age : Comparable[int] {}    // __eq__(other int), __ne__(other int)
 *
 * Without the Equatable of std/builtin, which a user trait of that name can hide, it is the class.
 */
static void add_root_eq_methods(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    TypeSpec *equatable_arg = find_equatable_arg(&sym->bases);

    add_root_eq_method(ps, kls, "__eq__", equatable_arg);
    add_root_eq_method(ps, kls, "__ne__", equatable_arg);
}

static void parse_klass(ParserState *ps, Stmt *stmt)
{
    KlassDeclStmt *kls = (KlassDeclStmt *)stmt;
    Symbol *sym = kls->sym;

    log_info("parse klass '%s' body", sym->name);

    check_class_prefix(ps, kls);

    ScopeKind scope_kind = (kls->kind == STMT_CLASS_KIND) ? SCOPE_CLASS : SCOPE_TRAIT;

    ParserScope *sc = enter_scope(ps, scope_kind, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = sym;

    /* parse class body */
    Stmt *s;
    vector_foreach(s, kls->stmts) {
        if (!s) continue;
        if (s->flags.st.flag) continue;
        if (s->kind == STMT_FUNC_KIND && !((FuncDeclStmt *)s)->sym) continue;
        if (s->kind == STMT_VAR_KIND && !((VarDeclStmt *)s)->sym) continue;
        parse_stmt(ps, s);
    }

    exit_scope(ps);
}

static void parse_return(ParserState *ps, Stmt *stmt)
{
    RetStmt *ret = (RetStmt *)stmt;
    Expr *exp = ret->exp;
    FuncSymbol *fn_sym = get_current_function(ps);
    TypeSpec *fn_ret = fn_sym->ret;

    if (exp) {
        exp->expected = fn_ret;
        exp->ctx = EXPR_CTX_LOAD;
        parser_visit_expr(ps, exp);
        if (!exp->ts) return;

        if (!fn_ret || fn_ret->kind == TYPE_NO_TYPE) {
            kl_error(ret->loc, "function '%s' has no return value.", fn_sym->name);
            return;
        }

        if (check_int_to_enum(ps, ret->loc, fn_sym->ret, exp->ts)) {
            // reported
        } else if (!type_spec_compatible(fn_sym->ret, exp->ts)) {
            kl_error(ret->loc, "return type mismatch in function '%s'", fn_sym->name);
        } else {
            log_info("return type check passed in function '%s'", fn_sym->name);
        }
        log_info("  expected type:");
        log_type_spec(fn_sym->ret);
        log_info("  actual type:");
        log_type_spec(exp->ts);
    } else {
        if (fn_ret && fn_ret->kind != TYPE_NO_TYPE) {
            kl_error(ret->loc, "function '%s' needs a return value.", fn_sym->name);
            return;
        }
    }
}

static int parse_simple_assign(ParserState *ps, AssignStmt *assign)
{
    Expr *lhs = assign->lhs;
    Expr *rhs = assign->rhs;
    Symbol *lhs_sym = lhs->sym;

    if (lhs->kind == EXPR_INDEX_KIND) {
        log_info("the lhs of assignment is an index expr, skip type check.");
        return 0;
    }

    if (lhs_sym->kind == SYM_VAR) {
        VarSymbol *var_sym = (VarSymbol *)lhs_sym;
        FuncSymbol *fn_sym = get_current_function(ps);
        // `__init__` may set the immutable fields of the object it builds: `x = v` or
        // `self.x = v`, never those of another object (`other.x = v`)
        int own_field =
            var_sym->scope == VAR_SCOPE_FIELD &&
            (lhs->kind == EXPR_ID_KIND ||
             (lhs->kind == EXPR_DOT_KIND && ((DotExpr *)lhs)->lhs->kind == EXPR_SELF_KIND));
        if (!own_field || !fn_sym || strcmp(fn_sym->name, "__init__")) {
            if (!(lhs_sym->flags & SYM_FLAGS_MUTABLE)) {
                kl_error(assign->loc, "cannot assign to immutable variable '%s'", lhs_sym->name);
                return -1;
            }
        }
        goto check_compatiable;
    }

    if (lhs_sym->kind == SYM_SHADOW_VAR) {
        ShadowVarSymbol *shadow_sym = (ShadowVarSymbol *)lhs_sym;
        Symbol *origin = shadow_sym->origin;
        if (!(origin->flags & SYM_FLAGS_MUTABLE)) {
            kl_error(assign->loc, "cannot assign to immutable variable '%s'", lhs_sym->name);
            return -1;
        }

        if (type_is_optional(rhs->ts)) {
            log_warn("type of shadow variable '%s' is changed to optional.", shadow_sym->name);
            log_info("from:");
            log_type_spec(lhs->ts);
            log_info("to:");
            log_type_spec(origin->ts);
            lhs->ts = origin->ts;
            lhs->sym = origin;
            remove_shadow_var(shadow_sym);
        } else {
            log_info("type of shadow variable '%s' is not changed.", shadow_sym->name);
        }

        goto check_compatiable;
    }

    kl_error(assign->loc, "Cannot assign to non-variable.");
    return -1;

check_compatiable:
    if (rhs->kind == EXPR_LITERAL_KIND) {
        log_info("rhs is literal, parse literal expr again with the type of lhs");
        rhs->ctx = EXPR_CTX_LOAD;
        rhs->expected = lhs->ts;
        parser_visit_expr(ps, rhs);
        if (!rhs->ts) return -1;
    }

    if (check_int_to_enum(ps, assign->loc, lhs->ts, rhs->ts)) return -1;

    if (!type_spec_compatible(lhs->ts, rhs->ts)) {
        if (!type_is_optional(lhs->ts) && expr_is_literal_null(rhs)) {
            kl_error(assign->loc, "Cannot assign nil to non-nullable type.");
        } else {
            kl_error(assign->loc, "Types of two sides are not matched.");
        }
        printf("lhs:");
        print_type_spec(lhs->ts);
        printf(" =/= rhs:");
        print_type_spec(rhs->ts);
        printf("\n");
        return -1;
    } else {
        log_info("assignment type check passed.");
        log_info("  declared type:");
        log_type_spec(lhs->ts);
        log_info("  rhs type:");
        log_type_spec(rhs->ts);
        return 0;
    }
}

static char *get_inplace_op_str(AssignOpKind op)
{
    switch (op) {
        case OP_PLUS_ASSIGN:
            return "__iadd__";
        case OP_MINUS_ASSIGN:
            return "__isub__";
        case OP_MULT_ASSIGN:
            return "__imul__";
        case OP_DIV_ASSIGN:
            return "__idiv__";
        case OP_MOD_ASSIGN:
            return "__imod__";
        /* bit operator */
        case OP_AND_ASSIGN:
            return "__ibitand__";
        case OP_OR_ASSIGN:
            return "__ibitor__";
        case OP_XOR_ASSIGN:
            return "__ibitxor__";
        case OP_SHL_ASSIGN:
            return "__ishl__";
        case OP_SHR_ASSIGN:
            return "__ishr__";
        default:
            UNREACHABLE();
            return NULL;
    }
}

static char *get_inplace_binary_op_str(AssignOpKind op)
{
    switch (op) {
        case OP_PLUS_ASSIGN:
            return "__add__";
        case OP_MINUS_ASSIGN:
            return "__sub__";
        case OP_MULT_ASSIGN:
            return "__mul__";
        case OP_DIV_ASSIGN:
            return "__div__";
        case OP_MOD_ASSIGN:
            return "__mod__";
        /* bit operator */
        case OP_AND_ASSIGN:
            return "__bitand__";
        case OP_OR_ASSIGN:
            return "__bitor__";
        case OP_XOR_ASSIGN:
            return "__bitxor__";
        case OP_SHL_ASSIGN:
            return "__shl__";
        case OP_SHR_ASSIGN:
            return "__shr__";
        default:
            UNREACHABLE();
            return NULL;
    }
}

static BiOpKind get_inplace_binary_op(AssignOpKind op)
{
    switch (op) {
        case OP_PLUS_ASSIGN:
            return BINARY_ADD;
        case OP_MINUS_ASSIGN:
            return BINARY_SUB;
        case OP_MULT_ASSIGN:
            return BINARY_MUL;
        case OP_DIV_ASSIGN:
            return BINARY_DIV;
        case OP_MOD_ASSIGN:
            return BINARY_MOD;
        case OP_SHL_ASSIGN:
            return BINARY_SHL;
        case OP_SHR_ASSIGN:
            return BINARY_SHR;
        case OP_AND_ASSIGN:
            return BINARY_BIT_AND;
        case OP_OR_ASSIGN:
            return BINARY_BIT_OR;
        case OP_XOR_ASSIGN:
            return BINARY_BIT_XOR;
        default:
            UNREACHABLE();
            return 0;
    }
}

/* Resolve a method name against a class or an instance symbol. Compound
 * assignment probes the in-place / binary operator hooks through this. */
static Symbol *get_operator_method(ParserState *ps, Symbol *kls_sym, char *name)
{
    if (kls_sym->kind == SYM_INSTANCE) {
        return get_instance_method((InstanceSymbol *)kls_sym, name, ps);
    }
    return stbl_get(kls_sym->stbl, name);
}

static int parse_inplace_assign(ParserState *ps, AssignStmt *assign)
{
    Expr *lhs = assign->lhs;
    Expr *rhs = assign->rhs;
    AssignOpKind op = assign->op;

    if (type_is_enum(lhs->ts) || type_is_enum(rhs->ts)) {
        kl_error(assign->loc, "enum does not support compound assignment.");
        return -1;
    }

    Symbol *kls_sym = get_symbol_by_id(lhs->ts->sym_id);
    ASSERT(kls_sym);

    if (kls_sym->kind != SYM_CLASS && kls_sym->kind != SYM_INSTANCE) {
        kl_error(assign->loc, "inplace assignment is not supported for '%s' type.", kls_sym->name);
        return -1;
    }

    /* `a op= b` uses the in-place hook `__iop__` if the type has it, else the binary hook `__op__`
     * (`a = a op b`); either way it takes one argument of the type of `b` and its result is
     * assigned back to `a`. */
    char *op_name = get_inplace_op_str(op);
    char *bi_op_name = get_inplace_binary_op_str(op);
    char *fn_name = op_name;
    Symbol *op_sym = get_operator_method(ps, kls_sym, op_name);
    if (!op_sym) {
        fn_name = bi_op_name;
        op_sym = get_operator_method(ps, kls_sym, bi_op_name);
    }

    if (!op_sym) {
        kl_error(assign->loc, "neither '%s' nor '%s' is defined for class '%s'.", op_name,
                 bi_op_name, kls_sym->name);
        return -1;
    }

    if (op_sym->kind != SYM_FUNC) {
        kl_error(assign->loc, "'%s' in class '%s' is not a function.", fn_name, kls_sym->name);
        return -1;
    }

    FuncSymbol *fn_sym = (FuncSymbol *)op_sym;
    if (vector_size(fn_sym->params) != 1) {
        kl_error(assign->loc,
                 "inplace operator '%s' in class '%s' must have exactly one parameter.", fn_name,
                 kls_sym->name);
        return -1;
    }

    ArgInfo *arg_info = vector_get(fn_sym->params, 0);
    TypeSpec *param_ts = arg_info->ts;

    if (!type_spec_compatible(param_ts, rhs->ts)) {
        kl_error(assign->loc, "Types of two sides are not matched in inplace assignment.");
        printf("lhs:");
        print_type_spec(param_ts);
        printf(" =/= rhs:");
        print_type_spec(rhs->ts);
        printf("\n");
        return -1;
    }

    if (!fn_sym->ret || !type_spec_compatible(lhs->ts, fn_sym->ret)) {
        BUF(lbuf);
        BUF(rbuf);
        type_spec_print(lhs->ts, &lbuf);
        if (fn_sym->ret) {
            type_spec_print(fn_sym->ret, &rbuf);
        } else {
            buf_write_str(&rbuf, "void");
        }
        kl_error(assign->loc, "the result '%s' of '%s' cannot be assigned back to '%s'.",
                 BUF_STR(rbuf), fn_name, BUF_STR(lbuf));
        FINI_BUF(lbuf);
        FINI_BUF(rbuf);
        return -1;
    }

    if (op == OP_SHL_ASSIGN || op == OP_SHR_ASSIGN) check_shift_count(ps, lhs->ts, rhs);

    if (fn_name == bi_op_name) {
        assign->bin_exp = expr_from_binary(get_inplace_binary_op(op), assign->op_loc, lhs, rhs);
        expr_set_loc(assign->bin_exp, assign->loc);
        assign->bin_exp->ts = fn_sym->ret;
        return 0;
    }

    assign->fn_sym = fn_sym;

    log_info("inplace assignment type check passed.");
    log_info("  lhs type:");
    log_type_spec(param_ts);
    log_info("  rhs type:");
    log_type_spec(rhs->ts);

    return 0;
}

static void parse_assign(ParserState *ps, Stmt *stmt)
{
    AssignStmt *assign = (AssignStmt *)stmt;
    AssignOpKind op = assign->op;

    Expr *lhs = assign->lhs;
    Expr *rhs = assign->rhs;

    /* an untyped lambda rhs takes its parameter types from the assigned variable, so
       it waits until the lhs is resolved; a composite literal waits too, and passes
       the type on to the lambdas nested inside it */
    int deferred = op == OP_ASSIGN && expr_needs_infer(rhs);

    /* a generic call may take its type parameters from the assigned variable, the same way */
    if (op == OP_ASSIGN && rhs->kind == EXPR_CALL_KIND) ((CallExpr *)rhs)->may_wait = 1;

    rhs->ctx = EXPR_CTX_LOAD;
    if (!deferred) {
        parser_visit_expr(ps, rhs);
        if (op == OP_ASSIGN && expr_needs_infer(rhs)) deferred = 1;
    }

    if (op == OP_ASSIGN) {
        log_info("simple assignment detected.");
        lhs->ctx = EXPR_CTX_STORE;
        lhs->arg = rhs;
        parser_visit_expr(ps, lhs);
        if (!lhs->ts) return;
        if (deferred) {
            resolve_as_expected(ps, rhs, lhs->ts);
            lhs->arg = NULL;
        }
        if (!rhs->ts) return;
        parse_literal_as_expected(ps, rhs, lhs->ts);
        parse_simple_assign(ps, assign);
    } else {
        log_info("compound assignment detected.");
        lhs->ctx = EXPR_CTX_LOAD_STORE;
        lhs->arg = rhs;
        parser_visit_expr(ps, lhs);
        if (!lhs->ts || !rhs->ts) return;
        Symbol *lhs_sym = lhs->sym;
        if (!(lhs_sym->flags & SYM_FLAGS_MUTABLE)) {
            kl_error(assign->loc, "cannot assign to immutable variable '%s'", lhs_sym->name);
            return;
        }
        parse_inplace_assign(ps, assign);
    }
}

// (a, b) = t: the targets must be variables and all of them must be mutable
static int check_var_list(ParserState *ps, Vector *targets)
{
    int ok = 1;
    Expr *target;
    vector_foreach(target, targets) {
        if (target->kind != EXPR_ID_KIND) {
            kl_error(target->loc, "only variables can be assigned in a tuple assignment.");
            ok = 0;
            continue;
        }
        // a narrowed variable has no flags, they are on its origin
        Symbol *sym = target->sym;
        if (sym->kind == SYM_SHADOW_VAR) sym = ((ShadowVarSymbol *)sym)->origin;
        if (!(sym->flags & SYM_FLAGS_MUTABLE)) {
            kl_error(target->loc, "cannot assign to immutable variable '%s'", sym->name);
            ok = 0;
        }
    }
    return ok ? 0 : -1;
}

// (a, b) = t: 't' must be a tuple, return its instance symbol or NULL
static InstanceSymbol *get_tuple_instance(ParserState *ps, Expr *exp)
{
    if (type_is_tuple(exp->ts)) {
        Symbol *sym = get_symbol_by_id(exp->ts->sym_id);
        if (sym && sym->kind == SYM_INSTANCE) return (InstanceSymbol *)sym;
    }

    BUF(buf);
    type_spec_print(exp->ts, &buf);
    if (is_optional_tuple(exp->ts)) {
        kl_error(exp->loc, "cannot destructure optional type '%s', unwrap it first.", BUF_STR(buf));
    } else {
        kl_error(exp->loc, "cannot destructure non-tuple type '%s'.", BUF_STR(buf));
    }
    FINI_BUF(buf);
    return NULL;
}

static void parse_tuple_assign(ParserState *ps, Stmt *stmt)
{
    TupleAssignStmt *s = (TupleAssignStmt *)stmt;
    Expr *lhs = s->lhs;
    Expr *rhs = s->rhs;

    // 1. the grammar only accepts a tuple literal as the targets
    ASSERT(lhs->kind == EXPR_TUPLE_KIND);

    // 2. only '=', no '+=', '-=' ...
    if (s->op != OP_ASSIGN) {
        kl_error(s->op_loc, "only '=' can assign to a tuple.");
        return;
    }

    // 3. visit lhs, an unknown variable is reported here
    lhs->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, lhs);
    if (!lhs->ts) return;

    // 4. lhs must be a list of mutable variables
    Vector *targets = ((TupleExpr *)lhs)->vec;
    if (check_var_list(ps, targets) < 0) return;

    // 5. visit rhs, a tuple literal takes the types of the variables,
    //    e.g. (a, b) = (1, nil) with 'a int8' and 'b int?'
    rhs->expected = lhs->ts;
    rhs->ctx = EXPR_CTX_LOAD;
    parser_visit_expr(ps, rhs);
    if (!rhs->ts) return;

    // 6. rhs must be a tuple
    InstanceSymbol *inst_sym = get_tuple_instance(ps, rhs);
    if (!inst_sym) return;

    // 7. the two sizes must be equal
    int size = vector_size(targets);
    if (vector_size(inst_sym->tp_args) != size) {
        kl_error(rhs->loc, "%d names cannot destructure a tuple of %d elements.", size,
                 vector_size(inst_sym->tp_args));
        return;
    }

    // 8. each element must be compatible with its variable
    for (int i = 0; i < size; i++) {
        Expr *target = vector_get(targets, i);
        TypeSpec *elem_ts = vector_get(inst_sym->tp_args, i);
        if (!type_spec_compatible(target->ts, elem_ts)) {
            kl_error(target->loc, "Types of two sides are not matched.");
            printf("lhs:");
            print_type_spec(target->ts);
            printf(" =/= rhs:");
            print_type_spec(elem_ts);
            printf("\n");
        }
    }
}

ParserScope *find_loop_scope(ParserState *ps)
{
    ParserScope *sc = ps->scope;
    while (sc) {
        if (sc->block_type == WHILE_BLOCK || sc->block_type == WHILE_LET_BLOCK ||
            sc->block_type == FOR_BLOCK)
            return sc;
        sc = sc->next;
    }
    return NULL;
}

static void parse_break(ParserState *ps, Stmt *s)
{
    ParserScope *sc = find_loop_scope(ps);
    if (!sc) {
        kl_error(s->loc, "break statement must be inside a loop.");
    } else {
        log_info("scope-%d('%s') has break statement", sc->depth, sc->name);
    }
}

static void parse_continue(ParserState *ps, Stmt *s)
{
    ParserScope *sc = find_loop_scope(ps);
    if (!sc) {
        kl_error(s->loc, "continue statement must be inside a loop.");
    } else {
        log_info("scope-%d('%s') has continue statement", sc->depth, sc->name);
    }
}

// enum is fully declared when the top level statements are collected
static void parse_enum_decl(ParserState *ps, Stmt *stmt)
{
    // do nothing here.
}

static void parse_type_alias(ParserState *ps, Stmt *stmt)
{
    // the alias symbol is registered in parse_top_stmt
}

void parse_stmt(ParserState *ps, Stmt *stmt)
{
    if (!stmt) return;

    /* if errors is greater than MAX_ERRORS, stop parsing */
    if (ps->errors >= MAX_ERRORS) return;

    /* clang-format off */
    static void (*handlers[STMT_MAX_KIND])(ParserState *, Stmt *) = {
        [STMT_IMPORT_KIND]    = parse_import,
        [STMT_LINK_KIND]      = parse_link,
        [STMT_VAR_KIND]       = parse_var_decl,
        [STMT_FUNC_KIND]      = parse_func_decl,
        [STMT_CLASS_KIND]     = parse_klass,
        [STMT_TRAIT_KIND]     = parse_klass,
        [STMT_RETURN_KIND]    = parse_return,
        [STMT_ASSIGN_KIND]    = parse_assign,
        [STMT_TUPLE_ASSIGN_KIND] = parse_tuple_assign,
        [STMT_BREAK_KIND]     = parse_break,
        [STMT_CONTINUE_KIND]  = parse_continue,
        [STMT_EXPR_KIND]      = parse_expr,
        [STMT_BLOCK_KIND]     = parse_block_stmt,
        [STMT_IF_KIND]        = parse_if,
        [STMT_WHILE_KIND]     = parse_while,
        [STMT_FOR_KIND]       = parse_for,
        [STMT_SWITCH_KIND]    = parse_switch,
        [STMT_IF_LET_KIND]    = parse_if_let,
        [STMT_WHILE_LET_KIND] = parse_while_let,
        [STMT_WITH_KIND]      = parse_with,
        [STMT_TUPLE_DECL_KIND] = parse_tuple_decl,
        [STMT_ENUM_KIND]      = parse_enum_decl,
        [STMT_TYPE_ALIAS_KIND] = parse_type_alias,
    };
    /* clang-format on */

    handlers[stmt->kind](ps, stmt);
}

static void inherit_trait_methods(KlassSymbol *sym, Loc loc, ParserState *ps)
{
    Vector *funcs = vector_create_ptr();

    TypeSpec *base_ts;
    vector_foreach(base_ts, &sym->lro) {
        if (!base_ts) continue;

        Symbol *base_sym = get_symbol_by_id(base_ts->sym_id);
        if (!base_sym) {
            UNREACHABLE();
            continue;
        }

        if (base_sym == (Symbol *)sym) {
            // self type, skip
            continue;
        }

        ASSERT(base_sym->kind == SYM_TRAIT);
        KlassSymbol *trait_sym = (KlassSymbol *)base_sym;

        Symbol *fn_sym;
        vector_foreach(fn_sym, trait_sym->funcs) {
            if (fn_sym->kind != SYM_FUNC) continue;
            // check method name conflict
            Symbol *existing_fn = stbl_get(sym->stbl, fn_sym->name);
            if (existing_fn) {
                kl_error(loc,
                         "method '%s' inherited from trait '%s' conflicts with existing symbol in "
                         "trait '%s'.",
                         fn_sym->name, trait_sym->name, sym->name);
                continue;
            }

            // inherit method; `sym` owns it and defines its interface slot order
            Symbol *inherited_fn = stbl_add_inherited_func(sym->stbl, fn_sym, sym, trait_sym);
            vector_push_back(funcs, &inherited_fn);
            log_info("inherited method '%s' from trait '%s'", fn_sym->name, trait_sym->name);
        }
    }

    vector_concat(funcs, sym->funcs);
    vector_destroy(sym->funcs);
    sym->funcs = funcs;
}

static void parse_klass_meta(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    ScopeKind scope_kind = (kls->kind == STMT_CLASS_KIND) ? SCOPE_CLASS : SCOPE_TRAIT;

    log_info("parsing metadata for klass/trait '%s'", sym->name);

    if (sym->status != SYM_UNRESOLVED) {
        log_info("klass/trait '%s' is resolving or resolved.", sym->name);
        return;
    }

    sym->status = SYM_RESOLVING;

    ParserScope *sc = enter_scope(ps, scope_kind, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = (Symbol *)sym;

    // parse type parameter's bounds
    parse_type_params(ps, kls->tps, (Symbol *)sym);

    /* add Hashable and Printable traits */
    add_root_traits(ps, kls);

    /* parse base traits */
    parse_bases(ps, kls);

    if (kls->kind == STMT_CLASS_KIND) {
        /* add Equatable if the base traits do not bring it */
        add_root_equatable(ps, kls);

        /* if there is no root methods, add them automatically */
        add_root_eq_methods(ps, kls);
        try_to_add_root_methods(ps, kls);
    }

    exit_scope(ps);

    sym->status = SYM_RESOLVED;
}

/* The default value of a parameter: a literal, or a const (also `pkg.NAME`), whose
   literal is stored. 'ts' is the declared type (already resolved), NULL to take
   the value's type. */
static Literal *param_default_value(ParserState *ps, ParamDecl *param, TypeSpec *ts)
{
    Expr *e = param->value;
    if (e->kind != EXPR_LITERAL_KIND && e->kind != EXPR_ID_KIND && e->kind != EXPR_DOT_KIND) {
        kl_error(param->id.loc, "parameter '%s' needs a literal or const default value",
                 param->id.name);
        return NULL;
    }

    e->ctx = EXPR_CTX_LOAD;
    e->expected = ts;
    parser_visit_expr(ps, e);
    if (!e->ts) return NULL;

    /* a literal is inferred as the declared type when it can (1.5 for bfloat16),
       but a value of another type ('x float32 = "s"') must be rejected here too.
       A type parameter is left to the caller, which reports the dedicated error. */
    if (ts && !type_is_generic_var(ts) && !type_spec_compatible(ts, e->ts)) {
        kl_error(e->loc, "default value of parameter '%s' does not match its type.",
                 param->id.name);
        return NULL;
    }

    if (e->kind == EXPR_LITERAL_KIND) {
        LitExpr *le = (LitExpr *)e;
        if (le->which == LIT_EXPR_FLT && float_round_overflows(le->fval, le->ts)) {
            Symbol *tsym = get_symbol_by_id(le->ts->sym_id);
            kl_error(e->loc, "float literal overflow: value does not fit %s", tsym->name);
            return NULL;
        }
        return expr_to_literal(e);
    }

    Symbol *sym = e->sym;
    if (!sym || sym->kind != SYM_VAR || !(sym->flags & SYM_FLAGS_CONST)) {
        kl_error(param->id.loc, "parameter '%s' needs a literal or const default value",
                 param->id.name);
        return NULL;
    }

    /* a copy: the parameter symbol frees its literal, the const keeps its own */
    Literal *lit = ((VarSymbol *)sym)->lit;
    ASSERT(lit);
    Literal *copy = mm_alloc_obj(copy);
    *copy = *lit;
    return copy;
}

// Resolve the package part of a @mock target. Accepts the name the package is imported
// under in this file ("os", or the alias of `import "std/os" as x`) or its full path
// ("std/os"), which also covers `from "std/os" import getenv`.
static PkgSymbol *resolve_mock_package(ParserState *ps, char *name)
{
    Symbol *imp = stbl_get(ps->imported, name);
    if (imp && imp->kind == SYM_IMPORTED) {
        Symbol *origin = ((ImportedSymbol *)imp)->origin;
        if (origin && origin->kind == SYM_PACKAGE) return (PkgSymbol *)origin;
    }

    Symbol *pkg = stbl_get(ps->pm->imported, name);
    if (pkg && pkg->kind == SYM_PACKAGE) return (PkgSymbol *)pkg;

    return NULL;
}

// The @mock target stored in the klc, in the dot form the runtime parses:
// "<pkg path>.<func>" or "<pkg path>.<Class>.<method>". The package's full path is used
// whatever name it is imported under here, so the runtime rebuilds the same registry key
// ("<pkg path>::<func>") from the module's own import entry.
static char *mock_key(char *path, char *first, char *second)
{
    size_t len = strlen(path) + 1 + strlen(first) + (second ? 1 + strlen(second) : 0);
    char *key = mm_alloc(len + 1);
    if (second) {
        snprintf(key, len + 1, "%s.%s.%s", path, first, second);
    } else {
        snprintf(key, len + 1, "%s.%s", path, first);
    }
    return key;
}

// Canonicalize a dot-form mock target to the "::" registry key form, used to compare
// against a callee's package path and for diagnostics. Mirrors the runtime's '.' -> "::"
// conversion so the compile-time checks reason about the same key the runtime builds.
static char *mock_target_key(const char *target)
{
    size_t n = strlen(target);
    size_t dots = 0;
    for (size_t i = 0; i < n; i++) {
        if (target[i] == '.') dots++;
    }
    char *key = mm_alloc(n + dots + 1);
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (target[i] == '.') {
            key[j++] = ':';
            key[j++] = ':';
        } else {
            key[j++] = target[i];
        }
    }
    key[j] = '\0';
    return key;
}

// Report a second stub for the same target in this package. Whichever stub is checked
// second finds the first one's key, so the order the stubs are checked in does not matter.
// Only stubs that passed every check carry the key in ann_val, so an invalid stub does
// not claim the target.
static int check_mock_duplicate(ParserState *ps, FuncSymbol *stub, char *key, char *target, Loc loc)
{
    HashMapIter it;
    hashmap_iter_init(ps->pm->stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = hashmap_iter_entry(&it);
        if (sym == (Symbol *)stub || sym->kind != SYM_FUNC) continue;
        FuncSymbol *other = (FuncSymbol *)sym;
        if (!other->ann || !str_equal(other->ann, "mock") || !other->ann_val) continue;
        if (str_equal(other->ann_val, key)) {
            kl_error(loc,
                     "@mock stub '%s' has the same target as '%s' ('%s'); only one stub per "
                     "target is allowed",
                     stub->name, other->name, target);
            return 1;
        }
    }
    return 0;
}

// Resolve a @mock target ("pkg.func" or "pkg.Class.method") to the imported target
// function and verify the stub's parameters and return type match it. For a method
// target the stub declares the receiver explicitly as its first parameter, while the
// target method's params exclude the implicit self.
//
// On success the stub's target is rewritten to the package's full path in the dot form
// the runtime reads ("std/os.getenv"), which is what goes into the klc, so the runtime
// matches the package by its full path whatever name it is imported under here.
static void check_mock_signature(ParserState *ps, FuncSymbol *stub, FuncDeclStmt *fn)
{
    char *target = stub->ann_val;
    Loc loc = fn->id.loc;

    if (!target || !*target) {
        kl_error(loc, "@mock stub '%s' has no target", stub->name);
        return;
    }

    // split the target on '.' into up to 3 segments
    char *buf = str_dup(target);
    char *segs[3] = { NULL, NULL, NULL };
    int nseg = 0;
    char *p = buf;
    while (p && nseg < 3) {
        char *dot = strchr(p, '.');
        if (dot) *dot = '\0';
        segs[nseg++] = p;
        p = dot ? dot + 1 : NULL;
    }
    if (nseg < 2 || p) {
        kl_error(loc, "@mock target '%s' must be 'pkg.func' or 'pkg.Class.method'", target);
        mm_free(buf);
        return;
    }

    // The language core packages cannot be mocked: intrinsics (len/hash/str) are lowered to
    // special ops, and core types' operator methods / VM natives are not replaceable call sites.
    if (str_equal(segs[0], "std/builtin") || str_equal(segs[0], "std/prelude")) {
        kl_error(loc, "@mock target '%s': builtin functions cannot be mocked", target);
        mm_free(buf);
        return;
    }

    PkgSymbol *pkg = resolve_mock_package(ps, segs[0]);
    if (!pkg) {
        kl_error(loc, "@mock target '%s': package '%s' is not imported", target, segs[0]);
        mm_free(buf);
        return;
    }

    FuncSymbol *tgt = NULL;
    KlassSymbol *recv_kls = NULL;
    if (nseg == 2) {
        Symbol *s = stbl_get(pkg->stbl, segs[1]);
        if (!s || s->kind != SYM_FUNC) {
            kl_error(loc, "@mock target '%s': function '%s' not found in package '%s'", target,
                     segs[1], segs[0]);
            mm_free(buf);
            return;
        }
        tgt = (FuncSymbol *)s;
    } else {
        Symbol *ks = stbl_get(pkg->stbl, segs[1]);
        if (ks && ks->kind == SYM_TRAIT) {
            // calls through a trait value dispatch via the interface table, never through
            // an import entry, so a stub could never take effect
            kl_error(loc,
                     "@mock target '%s': '%s' is a trait; trait methods are called through the "
                     "interface table and cannot be mocked",
                     target, segs[1]);
            mm_free(buf);
            return;
        }
        if (!ks || ks->kind != SYM_CLASS) {
            kl_error(loc, "@mock target '%s': class '%s' not found in package '%s'", target,
                     segs[1], segs[0]);
            mm_free(buf);
            return;
        }
        recv_kls = (KlassSymbol *)ks;
        if (vector_size(&recv_kls->tps) > 0) {
            kl_error(loc, "@mock target '%s': class '%s' is generic; generic code cannot be mocked",
                     target, segs[1]);
            mm_free(buf);
            return;
        }
        Symbol *s = stbl_get(recv_kls->stbl, segs[2]);
        if (!s || s->kind != SYM_FUNC) {
            kl_error(loc, "@mock target '%s': method '%s' not found in class '%s'", target, segs[2],
                     segs[1]);
            mm_free(buf);
            return;
        }
        tgt = (FuncSymbol *)s;
    }

    if (vector_size(&tgt->tps) > 0) {
        kl_error(loc, "@mock target '%s': '%s' is generic; generic code cannot be mocked", target,
                 nseg == 2 ? segs[1] : segs[2]);
        mm_free(buf);
        return;
    }

    // canonical target: the package's full path, whatever it is imported as here.
    // The stub claims the target (ann_val rewritten to the key) only after every check
    // passes, so an invalid stub does not mask the signature errors of later stubs.
    char *key =
        nseg == 2 ? mock_key(pkg->path, segs[1], NULL) : mock_key(pkg->path, segs[1], segs[2]);
    mm_free(buf);

    if (!type_spec_equal_exact(stub->ret, tgt->ret)) {
        kl_error(loc, "@mock stub '%s' return type does not match target '%s'", stub->name, target);
        mm_free(key);
        return;
    }

    int stub_n = vector_size(stub->params);
    int tgt_n = vector_size(tgt->params);
    int offset = recv_kls ? 1 : 0;

    if (recv_kls) {
        if (stub_n < 1) {
            kl_error(loc,
                     "@mock stub '%s' for method '%s' must declare the receiver as its first "
                     "parameter",
                     stub->name, target);
            mm_free(key);
            return;
        }
        ArgInfo *recv = vector_get(stub->params, 0);
        if (!type_spec_equal_exact(recv->ts, recv_kls->instance_ts)) {
            kl_error(loc, "@mock stub '%s' receiver type does not match class '%s'", stub->name,
                     recv_kls->name);
            mm_free(key);
            return;
        }
    }

    if (stub_n - offset != tgt_n) {
        kl_error(loc, "@mock stub '%s' has %d parameter(s) but target '%s' expects %d", stub->name,
                 stub_n - offset, target, tgt_n);
        mm_free(key);
        return;
    }

    for (int i = 0; i < tgt_n; i++) {
        ArgInfo *sa = vector_get(stub->params, i + offset);
        ArgInfo *ta = vector_get(tgt->params, i);
        if (!type_spec_equal_exact(sa->ts, ta->ts)) {
            kl_error(loc,
                     "@mock stub '%s' parameter '%s' type does not match target '%s' parameter "
                     "'%s'",
                     stub->name, sa->name, target, ta->name);
            mm_free(key);
            return;
        }
    }

    // every check passed: the stub claims the target; a second valid stub for the same
    // target is rejected here
    if (check_mock_duplicate(ps, stub, key, target, loc)) {
        mm_free(key);
        return;
    }
    stub->ann_val = key;
}

/* In test mode every import of a mocked target in this module binds to its stub, so a
 * stub that references any mocked function -- its own target or another stub's -- may
 * recurse, directly or through a cycle of stubs. Stubs must be self-contained fakes.
 * Called from parse_ident and parse_dot: id and dot are the only ways a function symbol
 * enters an expression, so this covers calls, value loads and any other use. */
void check_mock_reference(ParserState *ps, FuncSymbol *callee, Loc loc)
{
    FuncSymbol *cur = get_current_function(ps);
    if (!cur || !cur->ann || !str_equal(cur->ann, "mock") || !cur->ann_val) return;
    // ann_val is canonicalized to the package full path (dot form) only after
    // check_mock_signature passes; compare in the "::" registry key form the runtime
    // builds from it. A target without a '.' is not a resolved mock target.
    if (!strchr(cur->ann_val, '.')) return;
    char *cur_key = mock_target_key(cur->ann_val);

    if (callee->origin) callee = (FuncSymbol *)callee->origin; // instance method
    // a mock target is always an imported symbol; local funcs can never be one
    if (!(callee->flags & SYM_FLAGS_EXT) || !callee->path) {
        mm_free(cur_key);
        return;
    }

    // funcs and methods carry their package's full path; a method's parent is its class
    Symbol *parent = (Symbol *)callee->parent;
    char *kls = (parent && parent->kind == SYM_CLASS) ? parent->name : NULL;

    size_t len = strlen(callee->path) + 2 + strlen(callee->name) + (kls ? 2 + strlen(kls) : 0);
    char *key = mm_alloc(len + 1);
    if (kls) {
        snprintf(key, len + 1, "%s::%s::%s", callee->path, kls, callee->name);
    } else {
        snprintf(key, len + 1, "%s::%s", callee->path, callee->name);
    }

    if (str_equal(key, cur_key)) {
        kl_error(loc,
                 "@mock stub '%s' cannot call or reference its own target '%s'; "
                 "the stub must fully replace the target",
                 cur->name, cur_key);
        mm_free(key);
        mm_free(cur_key);
        return;
    }

    // another stub's target: the reference would bind to that stub, coupling them and
    // possibly forming a recursion cycle. Only valid stubs carry a canonical target.
    HashMapIter it;
    hashmap_iter_init(ps->pm->stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = hashmap_iter_entry(&it);
        if (sym == (Symbol *)cur || sym->kind != SYM_FUNC) continue;
        FuncSymbol *other = (FuncSymbol *)sym;
        if (!other->ann || !str_equal(other->ann, "mock") || !other->ann_val) continue;
        if (!strchr(other->ann_val, '.')) continue;
        char *other_key = mock_target_key(other->ann_val);
        if (str_equal(other_key, key)) {
            kl_error(loc,
                     "@mock stub '%s' cannot reference mocked target '%s' (mocked by stub "
                     "'%s'); stubs must be self-contained",
                     cur->name, key, other->name);
            mm_free(other_key);
            break;
        }
        mm_free(other_key);
    }
    mm_free(key);
    mm_free(cur_key);
}

static void parse_func_meta(ParserState *ps, FuncDeclStmt *fn, int toplevel)
{
    FuncSymbol *sym = (FuncSymbol *)fn->sym;

    log_info("parsing function '%s' meta info", sym->name);

    if (sym->status != SYM_UNRESOLVED) {
        log_info("function '%s' is resolving or resolved.", sym->name);
        return;
    }

    sym->status = SYM_RESOLVING;

    ParserScope *sc = enter_scope(ps, SCOPE_FUNC, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = (Symbol *)sym;

    // parse type parameters
    parse_type_params(ps, fn->tps, (Symbol *)sym);

    // parse return type
    if (fn->ret) {
        TypeSpec *_ts = fn->ret;
        _ts = resolve_type(ps, _ts);
        check_type(ps, _ts);
        sym->ret = _ts;
    } else {
        // default return type is 'None'
        sym->ret = no_type_spec();
    }

    Vector *args = vector_create_ptr();

    int has_va_arg = 0;
    ParamDecl *param;
    vector_foreach(param, fn->args) {
        if (!param) continue;

        if (has_va_arg && !param->value) {
            kl_error(param->id.loc, "after variadic parameter must be the kw parameters.");
            return;
        }

        if (param->va_arg) {
            if (has_va_arg) {
                kl_error(param->id.loc, "only one variadic parameter is allowed.");
                return;
            }
            has_va_arg = 1;
        }

        ArgInfo *arg = mm_alloc_obj(arg);
        arg->name = param->id.name;
        arg->has_dfl_val = 0;

        TypeSpec *ts = param->type;
        if (ts) ts = resolve_type(ps, ts);
        Literal *dfl_val = NULL;
        Expr *e = param->value;
        if (!ts && !e) {
            kl_error(param->id.loc, "parameter '%s' must have a valid type", param->id.name);
            continue;
        }

        if (e) {
            /* an error here still declares the parameter, so its uses in the body are found */
            dfl_val = param_default_value(ps, param, ts);
            if (!ts) ts = e->ts;
        }

        if (ts) {
            check_type(ps, ts);
            /* a parameter whose type is a type parameter cannot have a default:
               the default literal has no concrete type to match against U.
               Report and drop the default, but keep parsing so the function and
               its specialized clones stay fully built (an early return would
               leave a half-resolved symbol that later crashes name mangling). */
            if (dfl_val && type_is_generic_var(ts)) {
                kl_error(param->id.loc,
                         "parameter '%s' of a generic type cannot have a default value",
                         param->id.name);
                dfl_val = NULL;
            }
        }

        Symbol *s = stbl_add_var(sc->stbl, param->id.name, ts, 0);
        if (!s) {
            kl_error(param->id.loc, "redefinition of parameter '%s' in function '%s'",
                     param->id.name, fn->id.name);
            return;
        }

        ((VarSymbol *)s)->scope = VAR_SCOPE_PARAM;
        if (dfl_val) {
            ((VarSymbol *)s)->lit = dfl_val;
            arg->has_dfl_val = 1;
            arg->dfl_val = dfl_val;
        }

        arg->sym = s;
        arg->ts = ts;
        vector_push_back(args, &arg);
    }

    sym->params = args;

    // update func's type
    TypeSpec *fn_ts = func_type_spec_from_arginfo(args, sym->ret);
    sym->ts = fn_ts;
    log_info("update function '%s' type as:", sym->name);
    log_type_spec(sym->ts);

    exit_scope(ps);

    sym->status = SYM_RESOLVED;

    if (sym->ann && str_equal(sym->ann, "mock")) check_mock_signature(ps, sym, fn);

    if (!has_specialized_meta((Stmt *)fn)) return;

    // the annotation of a method is dropped by _add_func()
    ASSERT(toplevel);
    Vector *tp_args_list = get_specialized_types_list((Stmt *)fn);
    update_specialized_func(sym, tp_args_list, ps);
}

static void parse_klass_member_meta(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;

    log_info("parsing klass/trait '%s' methods' meta info", sym->name);

    ScopeKind scope_kind = (kls->kind == STMT_CLASS_KIND) ? SCOPE_CLASS : SCOPE_TRAIT;

    ParserScope *sc = enter_scope(ps, scope_kind, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = (Symbol *)sym;

    /* compute vtbl info */
    compute_vtbl_info(sym);

    if (sym->kind == SYM_TRAIT) {
        // for trait, inherit methods from base traits
        inherit_trait_methods(sym, kls->loc, ps);
    }

    // fields are parsed later by parse_klass_field_meta(), after all signatures
    Stmt *stmt;
    vector_foreach(stmt, kls->stmts) {
        if (!stmt) continue;
        if (stmt->kind == STMT_FUNC_KIND) {
            FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
            if (fn->sym) parse_func_meta(ps, fn, 0);
        }
    }

    exit_scope(ps);
}

// A field initializer may call any method or top-level function, so fields are parsed
// after the signatures of all of them (see kl_parse_ast_klass_field_meta()).
static void parse_klass_field_meta(ParserState *ps, KlassDeclStmt *kls)
{
    KlassSymbol *sym = (KlassSymbol *)kls->sym;

    log_info("parsing klass/trait '%s' fields' meta info", sym->name);

    ScopeKind scope_kind = (kls->kind == STMT_CLASS_KIND) ? SCOPE_CLASS : SCOPE_TRAIT;

    ParserScope *sc = enter_scope(ps, scope_kind, 0, sym->name);
    sc->stbl = sym->stbl;
    sc->sym = (Symbol *)sym;

    Stmt *stmt;
    vector_foreach(stmt, kls->stmts) {
        if (!stmt) continue;
        if (stmt->kind == STMT_VAR_KIND) {
            VarDeclStmt *var = (VarDeclStmt *)stmt;
            if (var->sym) parse_var_decl(ps, stmt);
        }
    }

    exit_scope(ps);
}

/* register the pub name() function desugared from an enum (ast.c stmt_from_enum):
   same registration as a parsed top-level function, without the top-stmt dispatch */
static int parse_enum_name_func(ParserState *ps, Stmt *stmt)
{
    FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
    Symbol *sym = _add_func(ps, ps->pm->stbl, fn, 1);
    if (!sym) return 0;
    vector_push_back(&ps->fn_stmts, &stmt);
    vector_push_back(&ps->stmts, &stmt);
    sym->ps = ps;
    sym->arg = fn;
    return 1;
}

void kl_parse_ast_enum_name(ParserState *ps)
{
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    Stmt *stmt;
    vector_foreach(stmt, &ps->stmts) {
        if (stmt && stmt->kind == STMT_ENUM_KIND) {
            EnumDeclStmt *e = (EnumDeclStmt *)stmt;
            if (parse_enum_name_func(ps, e->name_func)) {
                /* ownership of the name function moved to ps->stmts */
                e->name_func = NULL;
            }
        }
    }

    exit_scope(ps);
}

void kl_parse_ast_klass_meta(ParserState *ps)
{
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    KlassDeclStmt *kls;
    vector_foreach(kls, &ps->kls_stmts) {
        if (!kls) continue;
        parse_klass_meta(ps, kls);
    }

    exit_scope(ps);
}

void kl_parse_ast_klass_func_meta(ParserState *ps)
{
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    KlassDeclStmt *kls;
    vector_foreach(kls, &ps->kls_stmts) {
        if (!kls) continue;
        parse_klass_member_meta(ps, kls);
    }

    exit_scope(ps);
}

void kl_parse_ast_klass_field_meta(ParserState *ps)
{
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    KlassDeclStmt *kls;
    vector_foreach(kls, &ps->kls_stmts) {
        if (!kls) continue;
        parse_klass_field_meta(ps, kls);
    }

    exit_scope(ps);
}

void kl_parse_ast_func_meta(ParserState *ps)
{
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    FuncDeclStmt *fn;
    vector_foreach(fn, &ps->fn_stmts) {
        if (!fn) continue;
        parse_func_meta(ps, fn, 1);
    }

    exit_scope(ps);
}

void kl_parse_ast(ParserState *ps)
{
    if (ps->status != PS_STATUS_UNRESOLVED) {
        log_info("AST '%s' is already resolving or resolved.", ps->filename);
        return;
    }

    ps->status = PS_STATUS_RESOLVING;

    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    Stmt *stmt;
    vector_foreach(stmt, &ps->stmts) {
        if (!stmt) continue;
        parse_stmt(ps, stmt);
    }

    /* parse static methods */
    Stmt *st;
    vector_foreach(st, &ps->static_methods) {
        FuncDeclStmt *fn_stmt = (FuncDeclStmt *)st;
        Symbol *fn_sym = fn_stmt->sym;
        Symbol *parent = fn_sym->parent;
        log_info("parse static method: %s::%s", parent->name, fn_sym->name);
        parse_stmt(ps, st);
    }

    ps->status = PS_STATUS_RESOLVED;

    exit_scope(ps);

    /* If there are errors, stop doing codegen. */
    if (ps->errors) return;

#ifndef NOLOG
    /* dump symbol tables */
    stbl_show(ps->pm->stbl);
#endif
}

static void init_parser_state(ParserState *ps, char *filename)
{
    ps->filename = str_dup(filename);
    vector_init_ptr(&ps->stmts);
    vector_init_ptr(&ps->fn_stmts);
    vector_init_ptr(&ps->kls_stmts);
    vector_init_ptr(&ps->shadows);
    vector_init_ptr(&ps->static_methods);
    vector_init_ptr(&ps->const_globals);
    ps->imported = stbl_new();
    INIT_BUF(ps->sbuf);
}

ParserState *new_parser_state(ParserModule *pm, char *path, char *display_name)
{
    FILE *in = fopen(path, "r");
    if (in == NULL) {
        kl_printf_error("%s: No such file or directory\n", path);
        return NULL;
    }

    ParserState *ps = mm_alloc_obj(ps);
    init_parser_state(ps, display_name ? display_name : path);
    ps->pm = pm;
    vector_push_back(&pm->pss, &ps);

    yyscan_t scanner;
    yylex_init_extra(ps, &scanner);
    yyset_in(in, scanner);
    /* make sure an aborted parse is not silent: 1 is a syntax error the
       recovery cannot handle (it discards tokens until input runs out, so the
       abort itself always looks like EOF), 2 is out of memory. err_loc/err_token
       hold the lookahead recorded when the error was detected: word the message
       as end-of-file only when the offending lookahead really was EOF.
     */
    int ret = yyparse(ps, scanner);
    if (ret != 0 && ps->errors == 0) {
        if (ret == 2) {
            printf(BOLD("%s: ") ERROR_PREFIX "out of memory while parsing.\n", ps->filename);
            ps->errors++;
        } else if (ps->err_loc.line > 0) {
            if (ps->err_token == 0) {
                kl_error(ps->err_loc, "unexpected end of file.");
            } else {
                kl_error(ps->err_loc, "syntax error.");
            }
        } else {
            printf(BOLD("%s: ") ERROR_PREFIX "unexpected end of file.\n", ps->filename);
            ps->errors++;
        }
    }
    yylex_destroy(scanner);

    fclose(in);

    return ps;
}

void free_parser_state(ParserState *ps)
{
    mm_free(ps->filename);

    stbl_free(ps->imported);

    vector_fini(&ps->kls_stmts);
    vector_fini(&ps->fn_stmts);
    vector_fini(&ps->static_methods);
    vector_fini(&ps->const_globals);

    Stmt *s;
    vector_foreach(s, &ps->stmts) {
        stmt_free(s);
    }
    vector_fini(&ps->stmts);

    vector_fini(&ps->shadows);
    FINI_BUF(ps->sbuf);
    mm_free(ps);
}

// only add symbol and do not add its type
static Symbol *_add_global(ParserState *ps, HashMap *stbl, VarDeclStmt *var)
{
    Ident *id = &var->id;
    TypeSpec *ts = var->type;
    Symbol *sym;

    int flags = parse_flags(&var->flags);
    if (var->which == VAR_DECL_VAR) flags |= SYM_FLAGS_MUTABLE;
    if (var->which == VAR_DECL_CONST) flags |= SYM_FLAGS_CONST;

    // don't add unresolved type
    if (ts && ts->kind == TYPE_UNRESOLVED) ts = NULL;
    sym = stbl_add_var(stbl, id->name, ts, flags);

    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    var->sym = sym;
    sym->arg = var;
    ((VarSymbol *)sym)->scope = VAR_SCOPE_GLOBAL;
    sym->path = ps->pm->pkg_path;
    ASSERT(sym->path);

    if (var->which == VAR_DECL_CONST) {
        vector_push_back(&ps->const_globals, &var);
    }

    return sym;
}

static int enum_name_is_valid(char *name)
{
    for (char *p = name; *p; ++p) {
        int upper = (*p >= 'A' && *p <= 'Z') || *p == '_';
        int digit = (*p >= '0' && *p <= '9');
        if (!upper && !digit) return 0;
    }
    return 1;
}

static Symbol *_add_enum(ParserState *ps, HashMap *stbl, EnumDeclStmt *e)
{
    Ident *id = &e->id;
    EnumSymbol *sym = stbl_add_enum(stbl, id->name, parse_flags(&e->flags));
    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    sym->path = ps->pm->pkg_path;
    sym->status = SYM_RESOLVED;
    sym->ts = enum_type_spec(sym->path, sym->name);
    sym->ts->sym_id = sym->id;

    int64_t next = 0;
    int overflow = 0;
    EnumMember *m;
    vector_foreach(m, e->members) {
        Ident *mid = &m->id;
        if (!enum_name_is_valid(mid->name)) {
            kl_error(mid->loc, "enum member '%s' must be upper case letters, digits or '_'",
                     mid->name);
            continue;
        }

        if (!m->has_value && overflow) {
            kl_error(mid->loc, "enum member '%s' overflows int64", mid->name);
            continue;
        }
        int64_t val = m->has_value ? m->value : next;

        int dup = 0;
        EnumMemberSym *old;
        vector_foreach_ptr(old, &sym->members) {
            if (str_equal(old->name, mid->name)) {
                kl_error(mid->loc, "duplicate enum member '%s'", mid->name);
                dup = 1;
                break;
            }
            if (old->val == val) {
                kl_error(mid->loc, "enum member '%s' has the same value %lld as '%s'", mid->name,
                         (long long)val, old->name);
                dup = 1;
                break;
            }
        }
        if (dup) continue;

        EnumMemberSym item = { mid->name, val };
        vector_push_back(&sym->members, &item);
        overflow = (val == INT64_MAX);
        next = overflow ? 0 : val + 1;
    }

    /* an enum always conforms to Printable, Hashable and Equatable[E] */
    enum_add_root_bases(sym, ps->pm->stbl, ps->pm);

    return (Symbol *)sym;
}

static Symbol *_add_type_alias(ParserState *ps, HashMap *stbl, TypeAliasDeclStmt *alias)
{
    Ident *id = &alias->id;
    ASSERT(alias->ts);

    int flags = parse_flags(&alias->flags);
    Symbol *sym = stbl_add_type_alias(stbl, id->name, alias->ts, flags);
    if (!sym) {
        kl_error(id->loc, "redefinition of '%s'", id->name);
        return NULL;
    }

    sym->path = ps->pm->pkg_path;
    sym->status = SYM_RESOLVED;
    sym->ps = ps;
    sym->loc = id->loc;
    return sym;
}

void parse_top_stmt(ParserState *ps, Stmt *stmt)
{
    if (!stmt) return;

    Symbol *sym = NULL;

    switch (stmt->kind) {
        case STMT_VAR_KIND: {
            VarDeclStmt *var = (VarDeclStmt *)stmt;
            sym = _add_global(ps, ps->pm->stbl, var);
            if (!sym) {
                stmt_free(stmt);
                return;
            }
            var->where = VAR_GLOBAL;
            sym->ps = ps;
            break;
        }
        case STMT_FUNC_KIND: {
            FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
            sym = _add_func(ps, ps->pm->stbl, fn, 1);
            if (!sym) {
                stmt_free(stmt);
                return;
            }
            vector_push_back(&ps->fn_stmts, &stmt);
            sym->ps = ps;
            sym->arg = fn;
            break;
        }
        case STMT_CLASS_KIND: {
            KlassDeclStmt *kls = (KlassDeclStmt *)stmt;
            sym = _add_klass(ps, ps->pm->stbl, kls, 0);
            if (!sym) {
                stmt_free(stmt);
                return;
            }
            vector_push_back(&ps->kls_stmts, &stmt);
            sym->ps = ps;
            sym->loc = kls->id.loc;
            sym->arg = kls;
            break;
        }
        case STMT_TRAIT_KIND: {
            KlassDeclStmt *kls = (KlassDeclStmt *)stmt;
            sym = _add_klass(ps, ps->pm->stbl, kls, 1);
            if (!sym) {
                stmt_free(stmt);
                return;
            }
            vector_push_back(&ps->kls_stmts, &stmt);
            sym->ps = ps;
            sym->arg = kls;
            break;
        }
        case STMT_ENUM_KIND: {
            EnumDeclStmt *e = (EnumDeclStmt *)stmt;
            sym = _add_enum(ps, ps->pm->stbl, e);
            if (!sym) {
                stmt_free(stmt);
                return;
            }
            sym->ps = ps;
            sym->loc = e->id.loc;
            break;
        }
        case STMT_TYPE_ALIAS_KIND: {
            TypeAliasDeclStmt *alias = (TypeAliasDeclStmt *)stmt;
            sym = _add_type_alias(ps, ps->pm->stbl, alias);
            if (!sym) {
                /* no symbol took ownership of the alias type */
                type_spec_free(alias->ts);
                stmt_free(stmt);
                return;
            }
            break;
        }
        case STMT_IMPORT_KIND: {
            ImportStmt *s = (ImportStmt *)stmt;
            ASSERT(s->path);
            PkgSymbol *pkg = import_package(ps->pm, s->path);
            if (!pkg) {
                kl_error(s->loc, "cannot import module '%s'", s->path);
                stmt_free(stmt);
                return;
            }
            if (pkg->status != SYM_RESOLVED) {
                fixup_traits_inherited_methods(pkg->stbl);
                pkg->status = SYM_RESOLVED;
            }

            if (s->alias) {
                ASSERT(!s->names);
                stbl_add_imported(ps->imported, (Symbol *)pkg, s->alias);
            } else if (s->names) {
                ASSERT(!s->alias);
                char *pkg_name;
                Vector *names = s->names;
                IdentAsIdent *item;
                vector_foreach_ptr(item, names) {
                    Symbol *origin = stbl_get(pkg->stbl, item->id.name);
                    if (!origin || !(origin->flags & SYM_FLAGS_PUBLIC)) {
                        kl_error(item->id.loc, "cannot import symbol '%s' from package '%s'",
                                 item->id.name, pkg->name);
                        continue;
                    }
                    pkg_name = item->id.name;
                    if (item->alias_id.name) {
                        pkg_name = item->alias_id.name;
                    }
                    stbl_add_imported(ps->imported, origin, pkg_name);
                }
            } else {
                char *pkg_name = strrchr(s->path, '/');
                pkg_name = pkg_name ? pkg_name + 1 : s->path;
                stbl_add_imported(ps->imported, (Symbol *)pkg, pkg_name);
            }
            break;
        }
        case STMT_LINK_KIND: {
            LinkStmt *s = (LinkStmt *)stmt;
            if (!s->path) {
                kl_error(s->loc, "link statement must have a path.");
                stmt_free(stmt);
                return;
            }
            vector_push_back(&ps->pm->links, &s->path);
            break;
        }
        default: {
            break;
        }
    }

    vector_push_back(&ps->stmts, &stmt);
}

#ifdef __cplusplus
}
#endif
