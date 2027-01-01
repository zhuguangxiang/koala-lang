/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <stdlib.h>
#include <string.h>
#include "atom.h"
#include "cmd.h"
#include "parser.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MOD ps->pm->m

#define CURRENT_FUNC ((KlrValue *)ps->scope->bb->func)
#define METHOD_SELF  (((KlrFunc *)CURRENT_FUNC)->self)

#define SET_IR_LOC(v, e) klr_set_loc(v, ps->filename, (e)->loc)

/*
 * Statement-level loc: a debugger stop point, attached only under -g.
 * Without -g the lineinfo keeps the source-expression density used by
 * exception tracebacks (issue-167 / issue-174).
 */
static void klr_set_dbginfo(ParserState *ps, KlrValue *val, Loc loc)
{
    if (!debug_info_enabled()) return;
    klr_set_loc(val, ps->filename, loc);
}

// the module being generated: klr_lower_type() needs its symbol table to look up the generic
// instances
static ParserModule *gen_pm;

/*
 * The type of a generic instance with its enum type arguments lowered, e.g. list[A] -> list[int64].
 * Return 'ts' itself when no type argument is an enum.
 */
static TypeSpec *lower_instance_type(TypeSpec *ts)
{
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym || sym->kind != SYM_INSTANCE) return ts;

    InstanceSymbol *inst = (InstanceSymbol *)sym;
    if (!inst->tp_args || !gen_pm) return ts;

    int changed = 0;
    Vector *args = vector_create_ptr();
    TypeSpec *arg;
    vector_foreach(arg, inst->tp_args) {
        TypeSpec *lowered = klr_lower_type(arg);
        if (lowered != arg) changed = 1;
        vector_push_back(args, &lowered);
    }

    TypeSpec *ret = ts;
    if (changed) {
        InstanceSymbol *lowered_inst =
            find_or_add_instance(gen_pm->stbl, inst->origin, args, gen_pm);
        if (lowered_inst) ret = lowered_inst->instance_ts;
    }
    vector_destroy(args);
    return ret;
}

TypeSpec *klr_lower_type(TypeSpec *ts)
{
    if (!ts) return ts;

    switch (ts->kind) {
        case TYPE_ENUM:
            return int64_type_spec();
        case TYPE_OPTIONAL: {
            // `A?` is `int64?`, `list[A]?` is `list[int64]?`
            TypeSpec *src = ts->opt.src;
            if (!src) return ts;
            TypeSpec *lowered = klr_lower_type(src);
            return lowered == src ? ts : optional_type_spec_intern(lowered);
        }
        case TYPE_KLASS:
            // a closed generic instance: list[A], Foo[A?]
            return lower_instance_type(ts);
        default:
            return ts;
    }
}

static void _add_all_intf_to_trait(KlrExtTrait *trait, KlassSymbol *kls_sym)
{
    ASSERT(vector_size(&trait->intfs) == 0);

    Vector *lro = &kls_sym->lro;

    TypeSpec *ts;
    vector_foreach(ts, lro) {
        if (!ts) continue;

        Symbol *sym = get_symbol_by_id(ts->sym_id);
        if (!sym) continue;
        if (sym->kind != SYM_TRAIT) continue;

        KlassSymbol *trait_kls = (KlassSymbol *)sym;
        Symbol *fn;
        vector_foreach(fn, trait_kls->funcs) {
            // The lro walk visits every base trait on its own, so an inherited entry here
            // is only a copy of a method that is added when its declaring trait is
            // visited. Skipping it keeps the slot order equal to the trait's `funcs`
            // order, which is the order build_class_intf_table() uses for the itable.
            if (fn->kind == SYM_INHERITED) continue;
            ASSERT(fn->kind == SYM_FUNC);
            FuncSymbol *func_sym = (FuncSymbol *)fn;
            klr_add_ext_intf(trait, func_sym->ret, func_sym->name);
        }
    }
}

// on-demand(used) intfs not all intfs in instance symbol.
// see: get_instance_method in parser_expr.c
// so here has some functions or inherited functions not in instance symbol, but in origin klass
// symbol.
static void _add_instance_used_intf_to_trait(KlrExtTrait *trait, InstanceSymbol *inst_sym)
{
    /* The trait value is found by name, so all instance symbols of the same type
       share it, and there can be several (one per symbol table, e.g. one added
       while a package's klc is loaded): then the slots exist already, and only
       the empty ones this instance uses are filled. */
    int filled = vector_size(&trait->intfs) > 0;
    int index = 0;

    KlassSymbol *kls_sym = (KlassSymbol *)inst_sym->origin;

    Vector *lro = &kls_sym->lro;

    TypeSpec *ts;
    vector_foreach(ts, lro) {
        if (!ts) continue;

        Symbol *sym = get_symbol_by_id(ts->sym_id);
        if (!sym) continue;
        if (sym->kind != SYM_TRAIT) continue;

        KlassSymbol *trait_kls = (KlassSymbol *)sym;
        Symbol *fn;
        vector_foreach(fn, trait_kls->funcs) {
            ASSERT(fn->kind == SYM_FUNC || fn->kind == SYM_INHERITED);
            if (fn->kind == SYM_INHERITED) {
                // iterate by lro, so ignore inherited functions, they are already in origin
                // klass's funcs.
                continue;
            }
            Symbol *_fn_inst_sym = stbl_get(inst_sym->stbl, fn->name);
            if (filled) {
                if (_fn_inst_sym && !vector_get(&trait->intfs, index)) {
                    ASSERT(_fn_inst_sym->kind == SYM_FUNC);
                    klr_set_ext_intf(trait, index, ((FuncSymbol *)_fn_inst_sym)->ret, fn->name);
                }
            } else if (_fn_inst_sym) {
                ASSERT(_fn_inst_sym->kind == SYM_FUNC);
                klr_add_ext_intf(trait, ((FuncSymbol *)_fn_inst_sym)->ret, fn->name);
            } else {
                // reserve a empty slot for unsed intf, so the index-slots are correctly matched
                // with origin trait's intfs.
                void *empty = NULL;
                vector_push_back(&trait->intfs, &empty);
            }
            index++;
        }
    }
}

// Get the KlrExtTrait of an external trait, creating it on demand with all of its
// interface slots filled (see _add_all_intf_to_trait).
static KlrExtTrait *_get_ext_trait(ParserState *ps, KlassSymbol *trait_sym)
{
    ASSERT(trait_sym && trait_sym->kind == SYM_TRAIT);
    ASSERT(trait_sym->flags & SYM_FLAGS_EXT);

    if (!trait_sym->ir_val) {
        Symbol *parent = trait_sym->parent;
        ASSERT(parent && parent->kind == SYM_PACKAGE);
        trait_sym->ir_val =
            klr_add_ext_trait(MOD, parent->name, trait_sym->instance_ts, trait_sym->name);
    }
    ASSERT(trait_sym->ir_val->kind == KLR_VALUE_EXT_TRAIT);

    KlrExtTrait *ext_trait = (KlrExtTrait *)trait_sym->ir_val;
    // klr_add_ext_trait() reuses the container of an already known trait of the same
    // name, so the slots may have been filled by somebody else already.
    if (vector_empty(&ext_trait->intfs)) _add_all_intf_to_trait(ext_trait, trait_sym);

    return ext_trait;
}

static void _intf_index_error(ParserState *ps, TypeSpec *obj_ts, TypeSpec *ts, Loc loc)
{
    BUF(buf1);
    type_spec_print(obj_ts, &buf1);
    BUF(buf2);
    type_spec_print(ts, &buf2);
    kl_error(loc, "'%s' does not implement interface '%s'", BUF_STR(buf1), BUF_STR(buf2));
    FINI_BUF(buf1);
    FINI_BUF(buf2);
}

static KlrValue *_build_opt_obj_intf_upcast(ParserState *ps, KlrValue *obj, TypeSpec *ts,
                                            char *name);

// obj: class or trait type
// ts: target trait type
static KlrValue *_build_obj_intf_upcast(ParserState *ps, KlrValue *obj, TypeSpec *ts, char *name)
{
    KlrBuilder bldr;

    // 1. the same type, no cast needed
    if (ts == obj->ts) return NULL;

    // 2. if target is `any` or `any?`, no intf conversion is needed: both keep the
    //    raw representation (a plain cast, no make_intf). `any` is special; only a
    //    real trait target (class -> trait, incl. class -> optional trait) boxes.
    if (type_is_any_or_opt_any(ts)) return NULL;

    // an optional source (`A?` -> `C?`): its value is converted under a nil check
    if (type_is_optional(obj->ts) && obj->ts->opt.src) {
        return _build_opt_obj_intf_upcast(ps, obj, ts, name);
    }

    // 3. normalize the target: `A?` denotes the same interface as `A`, and a generic
    //    instance (`Iterable[int]`) or an open generic ref (`Iterable<T>`, e.g. the
    //    unspecialized `__init__` prototype of a generic class) both denote the origin
    //    trait, whose canonical type spec is what the lro/itables are keyed by.
    ts = intf_canonical_ts(ts);

    // 4. the same type after normalization, no cast needed
    if (ts == obj->ts) return NULL;

    Symbol *ts_sym = get_symbol_by_id(ts->sym_id);
    Symbol *obj_sym = get_symbol_by_id(obj->ts->sym_id);

    // 5. no symbol found(e.g. an optional object type), no cast needed
    if (!ts_sym || !obj_sym) return NULL;

    // 6. an instance target denotes its origin trait (normally already done by
    //    intf_canonical_ts(), this keeps the upcast when it cannot normalize)
    if (ts_sym->kind == SYM_INSTANCE) {
        ts_sym = ((InstanceSymbol *)ts_sym)->origin;
    }

    // 7. only support class/trait -> trait upcast for now
    if (ts_sym->kind != SYM_TRAIT) return NULL;

    if (obj_sym->kind == SYM_INSTANCE) {
        obj_sym = ((InstanceSymbol *)obj_sym)->origin;
    }

    // 8. both sides denote the same trait, no cast needed. The type specs still
    //    differ when the target only adds nullability(`Getter[int]?`) or when one
    //    side is a closed instance and the other the open generic ref(`Getter[int]`
    //    vs. `Getter<T>`). The value already carries that trait's itable, so an
    //    upcast would wrongly swap it for one of its parent slots.
    if (ts_sym == obj_sym) return NULL;

    if (obj_sym->kind == SYM_CLASS) {
        klr_builder_end(&bldr, ps->scope->bb);
        int intf_index = get_intf_index(obj_sym, ts);
        if (intf_index < 0) {
            _intf_index_error(ps, obj->ts, ts, obj->loc.loc);
            return NULL;
        }
        return klr_build_make_intf(&bldr, obj, ts, intf_index, name);
    } else if (obj_sym->kind == SYM_TRAIT) {
        klr_builder_end(&bldr, ps->scope->bb);
        int intf_index = get_intf_index(obj_sym, ts);
        if (intf_index < 0) {
            _intf_index_error(ps, obj->ts, ts, obj->loc.loc);
            return NULL;
        }
        return klr_build_upcast_intf(&bldr, obj, ts, intf_index, name);
    } else if (type_is_generic_var(obj->ts)) {
        // a value of a type variable into a trait: a move for the generic function, the marker
        // where a specialized clone makes an intf value of a concrete class (specialize.c)
        klr_builder_end(&bldr, ps->scope->bb);
        return klr_build_cast(&bldr, obj, ts, name);
    } else {
        return NULL;
    }
}

// The same decision as _build_obj_intf_upcast() without emitting anything: a value of
// `src_ts` (a class or a trait) needs a conversion to the trait `ts`.
static int _intf_upcast_needed(TypeSpec *src_ts, TypeSpec *ts)
{
    if (!src_ts || !ts || type_is_any_or_opt_any(ts)) return 0;

    ts = intf_canonical_ts(ts);
    if (!ts || ts == src_ts) return 0;

    Symbol *ts_sym = get_symbol_by_id(ts->sym_id);
    Symbol *obj_sym = get_symbol_by_id(src_ts->sym_id);
    if (!ts_sym || !obj_sym) return 0;

    if (ts_sym->kind == SYM_INSTANCE) ts_sym = ((InstanceSymbol *)ts_sym)->origin;
    if (ts_sym->kind != SYM_TRAIT) return 0;

    if (obj_sym->kind == SYM_INSTANCE) obj_sym = ((InstanceSymbol *)obj_sym)->origin;
    if (ts_sym == obj_sym) return 0;

    return obj_sym->kind == SYM_CLASS || obj_sym->kind == SYM_TRAIT;
}

/*
 * `A?` -> `C?`: an optional value keeps the itable of its own type, so it is unwrapped,
 * upcast and stored in a result local; nil stays nil.
 *
 *      %r = local C?
 *      move %r, nil
 *      branch (obj != nil), intf-some, intf-end
 *  intf-some:
 *      %v = cast obj A? to A
 *      %u = upcast_intf %v A to C      (make_intf for a class)
 *      move %r, %u
 *      jmp intf-end
 *  intf-end:                           (the current block from now on)
 */
static KlrValue *_build_opt_obj_intf_upcast(ParserState *ps, KlrValue *obj, TypeSpec *ts,
                                            char *name)
{
    TypeSpec *src_ts = obj->ts->opt.src;
    // the type checker only lets an optional value go into an optional target
    if (!type_is_optional(ts)) return NULL;
    if (!_intf_upcast_needed(src_ts, ts)) return NULL;

    KlrValue *fn = CURRENT_FUNC;
    KlrBasicBlock *some_bb = klr_append_block(fn, "intf-some");
    KlrBasicBlock *end_bb = klr_append_block(fn, "intf-end");

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *result = klr_build_local_var(&bldr, ts, name);
    klr_build_move(&bldr, result, klr_const_none(MOD));
    KlrValue *cond = klr_build_cmpne(&bldr, obj, klr_const_none(MOD), "");
    klr_build_jmp_cond(&bldr, cond, some_bb, end_bb);

    // the not-nil path: unwrap the same way `!` does, then upcast
    ps->scope->bb = some_bb;
    klr_builder_end(&bldr, some_bb);
    KlrValue *val = klr_build_cast(&bldr, obj, src_ts, "");
    KlrValue *_val = _build_obj_intf_upcast(ps, val, ts, "");
    if (!_val) _val = val;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_move(&bldr, result, _val);
    klr_build_jmp(&bldr, end_bb);

    ps->scope->bb = end_bb;
    return result;
}

static void emit_ir_visit_expr(ParserState *ps, Expr *exp);
static void build_return(ParserState *ps, KlrValue *exp_val, Loc loc);

static void emit_ir_lambda(ParserState *ps, Expr *exp)
{
    LambdaExpr *lambda = (LambdaExpr *)exp;
    char name[64];
    int index = 0;
    do {
        snprintf(name, sizeof(name), "__lambda$%d", index++);
    } while (stbl_get(ps->pm->stbl, name));

    char *fn_name = atom(name);
    Vector *args = vector_create_ptr();
    Symbol *sym = stbl_add_func(ps->pm->stbl, fn_name, lambda->body->ts, args, 0);
    ASSERT(sym);
    FuncSymbol *func = (FuncSymbol *)sym;
    func->ts = exp->ts;
    func->status = SYM_RESOLVED;
    sym->path = ps->pm->pkg_path;

    KlrValue *fn = klr_add_func(MOD, func->ret, func->ts, fn_name);
    sym->ir_val = fn;
    ParamDecl *param;
    vector_foreach(param, lambda->params) {
        Symbol *param_sym = stbl_get(lambda->scope, param->id.name);
        ASSERT(param_sym && param_sym->ts);
        ArgInfo *arg = mm_alloc_obj(arg);
        arg->name = param_sym->name;
        arg->sym = param_sym;
        arg->ts = param_sym->ts;
        vector_push_back(args, &arg);
        param_sym->ir_val = klr_func_add_param(fn, arg->ts, arg->name);
    }

    ParserScope *scope = enter_scope(ps, SCOPE_FUNC, 0, fn_name);
    scope->sym = sym;
    scope->bb = klr_append_block(fn, "entry");
    emit_ir_visit_expr(ps, lambda->body);
    if (lambda->body->ir_val) {
        if (type_is_no_type(func->ret)) {
            KlrBuilder bldr;
            klr_builder_end(&bldr, scope->bb);
            KlrValue *ret_insn = klr_build_ret_void(&bldr);
            klr_set_dbginfo(ps, ret_insn, lambda->body->loc);
        } else {
            build_return(ps, lambda->body->ir_val, lambda->body->loc);
        }
    }
    if (dump_no_opt_ir_enabled()) {
        fprintf(stdout, "--- IR Dump After ir-gen(no-opt) ---\n");
        klr_print_func((KlrFunc *)fn, stdout);
    }
    exit_scope(ps);
    exp->ir_val = fn;
}

static KlrValue *_add_literal(ParserState *ps, Literal *lit)
{
    switch (lit->which) {
        case LIT_BOOL:
            return klr_const_bool(lit->bval, MOD);
        case LIT_INT: {
            TypeSpec *ts = NULL;
            if (lit->sign) {
                if (lit->len == 1)
                    ts = int8_type_spec();
                else if (lit->len == 2)
                    ts = int16_type_spec();
                else if (lit->len == 4)
                    ts = int32_type_spec();
                else if (lit->len == 8)
                    ts = int64_type_spec();
                else
                    UNREACHABLE();
                return klr_const_int(lit->ival, ts, MOD);
            } else {
                if (lit->len == 1)
                    ts = uint8_type_spec();
                else if (lit->len == 2)
                    ts = uint16_type_spec();
                else if (lit->len == 4)
                    ts = uint32_type_spec();
                else if (lit->len == 8)
                    ts = uint64_type_spec();
                else
                    UNREACHABLE();
                return klr_const_uint(lit->ival, ts, MOD);
            }
        }
        case LIT_FLT: {
            TypeSpec *ts = NULL;
            if (lit->len == 2) {
                ts = float16_type_spec();
            } else if (lit->len == 4) {
                ts = float32_type_spec();
            } else if (lit->len == 8) {
                ts = float64_type_spec();
            } else {
                UNREACHABLE();
            }
            return klr_const_float(lit->fval, ts, MOD);
        }
        case LIT_BFLT16:
            return klr_const_float(lit->fval, bfloat16_type_spec(), MOD);
        case LIT_STR:
            return klr_const_str(lit->sval, lit->len, MOD);
        case LIT_BYTES:
            return klr_const_bytes(lit->sval, lit->len, MOD);
        case LIT_NONE:
            return klr_const_none(MOD);
        default:
            UNREACHABLE();
    }
}

static KlrValue *get_callable(ParserState *ps, Symbol *sym);

/* bytes are mutable: an evaluation of a bytes constant copies it, like a list
 * literal. The copy is a plain static-method call, `bytes.from_bytes(lit)`:
 * the const-pool template stays read-only and the method returns a fresh
 * 0-based object. `b""` needs no copy: it is the shared empty bytes, and
 * nothing can be written through a zero-length array. */
static KlrValue *copy_if_bytes(ParserState *ps, KlrBuilder *bldr, KlrValue *val)
{
    if (!klr_is_const(val) || ((KlrConst *)val)->which != CONST_BYTES) return val;
    if (((KlrConst *)val)->len == 0) return val;

    /* The method is looked up in the class scope: no `bytes.from_bytes(...)`
     * call need exist in this module, so the symbol may have no IR value yet. */
    Symbol *kls_sym = get_symbol_by_id(val->ts->sym_id);
    ASSERT(kls_sym && kls_sym->kind == SYM_CLASS);
    Symbol *m_sym = stbl_get(kls_sym->stbl, "from_bytes");
    ASSERT(m_sym);
    KlrValue *fn = get_callable(ps, m_sym);
    if (klr_is_extfunc(fn)) ((KlrExtFunc *)fn)->proto = m_sym->ts;
    return klr_build_call(bldr, fn, val->ts, &val, 1, "");
}

static void emit_ir_ident(ParserState *ps, Expr *exp)
{
    IdentExpr *ident = (IdentExpr *)exp;
    Symbol *sym = ident->sym;
    if (!sym) {
        kl_error(ident->id.loc, "undefined symbol '%s'", ident->id.name);
        return;
    }

    if (!sym->ir_val) {
        if (sym->kind == SYM_SHADOW_VAR) {
            // copy ir_val from origin symbol
            ShadowVarSymbol *shadow_sym = (ShadowVarSymbol *)sym;
            sym->ir_val = shadow_sym->origin->ir_val;
        } else if (sym->kind == SYM_PACKAGE) {
            KlrExtModule *val = klr_add_ext_module(MOD, sym->name);
            sym->ir_val = (KlrValue *)val;
        } else {
            ASSERT(sym->flags & SYM_FLAGS_EXT);
            KlrValue *val = NULL;
            if (sym->kind == SYM_FUNC) {
                FuncSymbol *func_sym = (FuncSymbol *)sym;
                Symbol *parent = sym->parent;
                ASSERT(parent && parent->kind == SYM_PACKAGE);
                val = klr_add_ext_func(MOD, parent->name, func_sym->ret, sym->name);
                ((KlrExtFunc *)val)->proto = func_sym->ts;
            } else if (sym->kind == SYM_VAR) {
                Symbol *parent = sym->parent;
                ASSERT(parent && parent->kind == SYM_PACKAGE);
                if (sym->flags & SYM_FLAGS_CONST) {
                    val = _add_literal(ps, ((VarSymbol *)sym)->lit);
                } else {
                    val = klr_add_ext_global(MOD, parent->name, sym->ts, sym->name);
                }
            } else if (sym->kind == SYM_CLASS) {
                Symbol *parent = sym->parent;
                ASSERT(parent && parent->kind == SYM_PACKAGE);
                val = klr_add_ext_klass(MOD, parent->name, ((KlassSymbol *)sym)->instance_ts,
                                        sym->name);
            } else {
                UNREACHABLE();
            }
            sym->ir_val = val;
        }
    }

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    switch (sym->kind) {
        case SYM_VAR: {
            VarSymbol *var_sym = (VarSymbol *)sym;
            if (exp->ctx == EXPR_CTX_LOAD && (sym->flags & SYM_FLAGS_CONST) &&
                var_sym->scope != VAR_SCOPE_FIELD) {
                // a const is read as its literal; its module global is never loaded
                KlrValue *val =
                    klr_is_const(sym->ir_val) ? sym->ir_val : _add_literal(ps, var_sym->lit);
                exp->ir_val = copy_if_bytes(ps, &bldr, val);
            } else if (exp->ctx == EXPR_CTX_LOAD || exp->ctx == EXPR_CTX_LOAD_STORE) {
                if (var_sym->scope == VAR_SCOPE_GLOBAL) {
                    exp->ir_val = klr_build_get_global(&bldr, sym->ir_val);
                } else if (var_sym->scope == VAR_SCOPE_FIELD) {
                    KlrValue *self = METHOD_SELF;
                    exp->ir_val = klr_build_get_field(&bldr, self, sym->ir_val, exp->ts, "");
                } else {
                    exp->ir_val = sym->ir_val;
                }
            } else if (exp->ctx == EXPR_CTX_STORE) {
                exp->ir_val = sym->ir_val;
            } else if (exp->ctx == EXPR_CTX_CALL) {
                // __call__()
                exp->ir_val = sym->ir_val;
            } else {
                UNREACHABLE();
            }
            break;
        }

        case SYM_SHADOW_VAR: {
            Symbol *origin = ((ShadowVarSymbol *)sym)->origin;
            ShadowVarSymbol *shadow = (ShadowVarSymbol *)sym;
            ASSERT(shadow->is_narrow || type_is_optional(origin->ts));
            VarSymbol *var_sym = (VarSymbol *)origin;

            int readonly = origin->flags & SYM_FLAGS_MUTABLE ? 0 : 1;
            TypeSpec *ts = sym->ts;

            if (exp->ctx == EXPR_CTX_LOAD || exp->ctx == EXPR_CTX_LOAD_STORE) {
                if (!type_is_optional(ts)) {
                    // non-optional shadow var → unbox

                    KlrValue *val;
                    if (var_sym->scope == VAR_SCOPE_GLOBAL) {
                        val = klr_build_get_global(&bldr, origin->ir_val);
                    } else if (var_sym->scope == VAR_SCOPE_FIELD) {
                        KlrValue *self = METHOD_SELF;
                        val = klr_build_get_field(&bldr, self, origin->ir_val, origin->ts, "");
                    } else {
                        val = origin->ir_val;
                    }

                    if (val->ts != ts) {
                        KlrValue *unbox = klr_build_cast(&bldr, val, ts, "");
                        SET_IR_LOC(unbox, exp);
                        exp->ir_val = unbox;
                    } else {
                        SET_IR_LOC(val, exp);
                        exp->ir_val = val;
                    }
                } else {
                    // optional shadow var → no unbox, but a global/field still needs a load
                    if (var_sym->scope == VAR_SCOPE_GLOBAL) {
                        exp->ir_val = klr_build_get_global(&bldr, origin->ir_val);
                    } else if (var_sym->scope == VAR_SCOPE_FIELD) {
                        KlrValue *self = METHOD_SELF;
                        exp->ir_val =
                            klr_build_get_field(&bldr, self, origin->ir_val, origin->ts, "");
                    } else {
                        exp->ir_val = origin->ir_val;
                    }
                }
            } else {
                ASSERT(exp->ctx == EXPR_CTX_STORE);
                exp->ir_val = sym->ir_val;
            }

            break;
        }

        case SYM_FUNC: {
            ASSERT(sym->ir_val);
            exp->ir_val = sym->ir_val;
            break;
        }

        case SYM_CLASS: {
            ASSERT(sym->ir_val);
            exp->ir_val = sym->ir_val;
            break;
        }

        case SYM_PACKAGE: {
            ASSERT(sym->ir_val);
            exp->ir_val = sym->ir_val;
            break;
        }

        default: {
            UNREACHABLE();
            break;
        }
    }
}

static void emit_ir_literal(ParserState *ps, Expr *exp)
{
    LitExpr *lit = (LitExpr *)exp;
    KlrModule *m = MOD;

    switch (lit->which) {
        case LIT_EXPR_INT: {
            /* an enum literal is an int64 constant */
            TypeSpec *lit_ts = type_is_enum(lit->ts) ? int64_type_spec() : lit->ts;
            if (lit->sign) {
                exp->ir_val = klr_const_int(lit->ival, lit_ts, m);
            } else {
                exp->ir_val = klr_const_uint(lit->ival, lit_ts, m);
            }
            break;
        }
        case LIT_EXPR_FLT: {
            if (float_round_overflows(lit->fval, lit->ts)) {
                Symbol *tsym = get_symbol_by_id(lit->ts->sym_id);
                kl_error(exp->loc, "float literal overflow: value does not fit %s", tsym->name);
            }
            double v = round_to_float_type(lit->fval, lit->ts);
            exp->ir_val = klr_const_float(v, lit->ts, m);
            break;
        }
        case LIT_EXPR_BOOL: {
            exp->ir_val = klr_const_bool(lit->bval, m);
            break;
        }
        case LIT_EXPR_STR: {
            exp->ir_val = klr_const_str(lit->sval, lit->len, m);
            break;
        }
        case LIT_EXPR_BYTES: {
            exp->ir_val = klr_const_bytes(lit->sval, lit->len, m);
            if (ps->scope && ps->scope->bb) {
                SET_IR_LOC(exp->ir_val, exp);
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                exp->ir_val = copy_if_bytes(ps, &bldr, exp->ir_val);
            }
            break;
        }
        case LIT_EXPR_NONE: {
            exp->ir_val = klr_const_none(m);
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    SET_IR_LOC(exp->ir_val, exp);
}

static void emit_ir_self(ParserState *ps, Expr *exp)
{
    FuncSymbol *fn_sym = get_current_function(ps);
    ASSERT(fn_sym && fn_sym->kind == SYM_FUNC);
    ASSERT(fn_sym->ir_val);
    KlrFunc *fn_ir_val = (KlrFunc *)fn_sym->ir_val;
    ASSERT(fn_ir_val->kind == KLR_VALUE_FUNC);
    exp->ir_val = fn_ir_val->self;
    ASSERT(exp->ir_val);
}

static void emit_ir_type(ParserState *ps, Expr *exp)
{
    Symbol *sym = exp->sym;
    if (sym->kind == SYM_CLASS) {
        KlassSymbol *kls_sym = (KlassSymbol *)sym;
        if (sym->flags & SYM_FLAGS_EXT) {
            Symbol *parent = sym->parent;
            ASSERT(parent && parent->kind == SYM_PACKAGE);
            exp->ir_val = klr_add_ext_klass(MOD, parent->name, kls_sym->instance_ts, sym->name);
        } else {
            ASSERT(sym->ir_val);
            exp->ir_val = sym->ir_val;
        }
    } else if (sym->kind == SYM_INSTANCE) {
        InstanceSymbol *inst_sym = (InstanceSymbol *)sym;
        // follow the function instance logic (SYM_INSTANCE_FUNC reuses
        // origin->ir_val): a class instance reuses the origin klass IR;
        // the bound type args live in instance_ts
        Symbol *origin = inst_sym->origin;
        ASSERT(origin && origin->kind == SYM_CLASS);
        if (!origin->ir_val) {
            /*
             * The origin klass has no IR container in this module yet: it is
             * either external (loaded from a .klc) or a generic shell that is
             * only ever used through its instances. Create the container here
             * exactly as the SYM_CLASS branch above does, so every origin --
             * including a concrete class a generic instantiation was routed to
             * -- gets a real klass instead of a NULL IR value.
             */
            KlassSymbol *origin_kls = (KlassSymbol *)origin;
            if (origin->flags & SYM_FLAGS_EXT) {
                Symbol *parent = origin->parent;
                ASSERT(parent && parent->kind == SYM_PACKAGE);
                origin->ir_val =
                    klr_add_ext_klass(MOD, parent->name, origin_kls->instance_ts, origin->name);
            } else {
                origin->ir_val = klr_add_klass(MOD, origin_kls->instance_ts, origin->name);
            }
        }
        ASSERT(origin->ir_val);
        exp->ir_val = origin->ir_val;
    }
    sym->ir_val = exp->ir_val;
}

static KlrValue *emit_int_call(KlrBuilder *bldr, KlrValue *callee, KlrValue **args, int nargs)
{
    KlrValue *arg = args[0];
    TypeSpec *ts = callee->ts;
    if (arg->ts == ts) return arg;

    /* the constructors take a number only, a str is parsed with s.to_int() */
    ASSERT(type_is_int(ts) || type_is_uint(ts));
    ASSERT(nargs == 1);
    ASSERT(!type_is_str(arg->ts));
    return klr_build_cast(bldr, arg, ts, "");
}

// Parse a string literal as a float constant for `float64("...")` style
// conversions. The literal is validated at compile time, so the folded
// float constant can be passed directly without any runtime conversion.
// Like float literals in source code, "inf"/"-inf"/"nan" spellings are
// accepted and overflow (e.g. "1e400") folds to +/-inf (strtod semantics).
// Returns 1 on success, 0 if the literal is not a valid float.
static int parse_str_to_float(const char *buf, int len, double *out)
{
    if (len <= 0 || len >= 256) return 0;

    char tmp[256];
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    char *endptr = NULL;
    double val = strtod(tmp, &endptr);

    // strict mode: must consume all characters
    if (endptr != tmp + len) return 0;

    *out = val;
    return 1;
}

static KlrValue *emit_float_call(ParserState *ps, KlrBuilder *bldr, KlrValue *callee,
                                 KlrValue **args, int nargs, Expr *e)
{
    ASSERT(nargs == 1);
    KlrValue *arg = args[0];
    TypeSpec *ts = callee->ts;
    if (arg->ts == ts) return arg;

    if (!type_is_str(arg->ts)) {
        KlrValue *ret = klr_build_cast(bldr, arg, ts, "");
        return ret;
    }

    // str -> float only supports string literals: validate the literal at
    // compile time, then fold it into a float constant and pass it directly.
    // Runtime strings should use the native methods 'to_float()'/'to_float_or()'.
    if (!klr_is_const(arg) || ((KlrConst *)arg)->which != CONST_STR) {
        BUF(buf);
        type_spec_print(ts, &buf);
        kl_error(e->loc, "cannot convert a runtime str to '%s', use 'to_float()' instead",
                 BUF_STR(buf));
        FINI_BUF(buf);
        return klr_const_float(0.0, ts, MOD);
    }

    KlrConst *c = (KlrConst *)arg;
    double val = 0.0;
    if (!parse_str_to_float(c->sval, c->len, &val)) {
        kl_error(e->loc, "invalid float literal '%.*s'", c->len, c->sval);
        return klr_const_float(0.0, ts, MOD);
    }

    // narrow to the target float width, same as runtime float casts
    if (ts->int_flt_info.width == 4) {
        val = (double)(float)val;
    } else if (ts->int_flt_info.width == 2) {
        if (ts->kind == TYPE_BFLOAT16) {
            val = (double)(__bf16)val;
        } else {
            val = (double)(_Float16)val;
        }
    }

    return klr_const_float(val, ts, MOD);
}

static KlrValue *emit_str_call(KlrBuilder *bldr, KlrValue **args, int nargs)
{
    ASSERT(nargs == 1);
    KlrValue *arg = args[0];
    if (arg->ts->kind == TYPE_STR) return arg;
    return klr_build_str(bldr, arg, "");
}

static KlrValue *get_callable(ParserState *ps, Symbol *sym);
static TypeSpec *literal_type_arg(TypeSpec *ts, int index);
static KlrValue *literal_item(ParserState *ps, KlrValue *val, TypeSpec *elem_ts);

static KlrValue *emit_range_call(ParserState *ps, KlrBuilder *bldr, KlrValue *callee,
                                 KlrValue **args, int nargs)
{
    ASSERT(nargs == 3);

    int konst = 1;

    for (int i = 0; i < nargs; i++) {
        KlrValue *arg = args[i];
        if (!klr_is_const(arg)) {
            konst = 0;
            break;
        }
    }

    KlrValue *step = args[2];
    if (klr_is_const(step)) {
        KlrConst *kc = (KlrConst *)step;
        if (kc->which == CONST_INT && kc->ival == 0) {
            KlrModule *m = ps->pm->m;
            KlrLocInfo *loc = &step->loc;
            klr_error(loc, "range step cannot be zero");
        }
    }

    KlrValue *ret;

    if (konst) {
        ret = klr_const_range(args, callee->ts, MOD);
    } else {
        /* the plain construction of any class: `new` + `__init__`. The bounds are
         * already `int`, so no argument cast is needed. `__init__` is looked up in
         * the class scope: the `__init__` cache is only filled by a `range(...)`
         * call the parser resolved, which need not exist in this module. */
        Symbol *kls_sym = get_symbol_by_id(callee->ts->sym_id);
        ASSERT(kls_sym && kls_sym->kind == SYM_CLASS);
        Symbol *init_sym = stbl_get(kls_sym->stbl, "__init__");
        ASSERT(init_sym);
        KlrValue *init_fn = get_callable(ps, init_sym);

        ret = klr_build_new(bldr, callee, callee->ts, "");
        KlrValue *all[4] = { ret, args[0], args[1], args[2] };
        klr_builder_end(bldr, ps->scope->bb);
        klr_build_call(bldr, init_fn, no_type_spec(), all, 4, "");
    }
    return ret;
}

static KlrValue *emit_tuple_call(ParserState *ps, KlrBuilder *bldr, KlrValue *callee,
                                 KlrValue **args, int nargs)
{
    ASSERT(nargs == 1);
    KlrValue *arg = args[0];
    ASSERT(klr_is_const(arg) || arg->kind == KLR_VALUE_INSN);
    return arg;
}

/* `list(...)`: the plain construction of any class, `new` + `__init__`. The
 * elements arrive flattened (emit_ir_call unpacks the tuple the parser built
 * for `__init__(args ...T)`), so no intermediate tuple is allocated. A list is
 * mutable: always built afresh, never a const-pool entry. */
static KlrValue *emit_list_call(ParserState *ps, KlrBuilder *bldr, KlrValue *callee,
                                KlrValue **args, int nargs, TypeSpec *ret_ts)
{
    TypeSpec *elem_ts = literal_type_arg(ret_ts, 0);
    for (int i = 0; i < nargs; i++) {
        args[i] = literal_item(ps, args[i], elem_ts);
    }

    /* `__init__` is looked up in the class scope: the `__init__` cache is only
     * filled by a `list(...)` call the parser resolved, which need not exist in
     * this module (a bare `[1, 2]` literal never resolves one). */
    Symbol *kls_sym = get_symbol_by_id(callee->ts->sym_id);
    ASSERT(kls_sym && kls_sym->kind == SYM_CLASS);
    Symbol *init_sym = stbl_get(kls_sym->stbl, "__init__");
    ASSERT(init_sym);
    KlrValue *init_fn = get_callable(ps, init_sym);
    if (klr_is_extfunc(init_fn)) ((KlrExtFunc *)init_fn)->proto = init_sym->ts;

    KlrValue *ret = klr_build_new(bldr, callee, ret_ts, "");
    KlrValue *all[nargs + 1];
    all[0] = ret;
    for (int i = 0; i < nargs; i++) {
        all[i + 1] = args[i];
    }
    klr_builder_end(bldr, ps->scope->bb);
    klr_build_call(bldr, init_fn, no_type_spec(), all, nargs + 1, "");
    return ret;
}

/* A variadic parameter `xs ...Trait` gathers its arguments into a tuple, so the
 * per-argument upcast in update_call_args sees only the tuple wrapper (a va_list
 * target has no symbol, so _build_obj_intf_upcast leaves it untouched). Box each
 * element to the trait here, mirroring the class->trait make_intf of a normal
 * argument. `...any` keeps the raw representation (the `any` rule needs no
 * make_intf), and a va_list value forwarded verbatim was already boxed at its own
 * call site, so both leave the tuple untouched. The rebuilt tuple replaces the
 * original, which becomes dead and is pruned by dce. */
static KlrValue *_build_valist_intf_upcast(ParserState *ps, KlrValue *arg, TypeSpec *elem_ts)
{
    if (type_is_any_or_opt_any(elem_ts)) return NULL;
    if (!klr_is_insn(arg)) return NULL;
    KlrInsn *insn = (KlrInsn *)arg;
    if (insn->code != OP_BUILD_TUPLE) return NULL;

    int n = insn->num_opers;
    if (n == 0) return NULL;

    KlrValue *items[n];
    int changed = 0;
    for (int i = 0; i < n; i++) {
        KlrValue *elem = insn_oper_value(insn, i);
        KlrValue *boxed = _build_obj_intf_upcast(ps, elem, elem_ts, "");
        if (boxed) {
            items[i] = boxed;
            changed = 1;
        } else {
            items[i] = elem;
        }
    }
    if (!changed) return NULL;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    return klr_build_tuple(&bldr, items, n, arg->ts, "");
}

static void update_call_args(ParserState *ps, KlrValue **args, int nargs, TypeSpec *proto_ts)
{
    if (!proto_ts) {
        ASSERT(nargs == 0);
        return;
    }

    ASSERT(proto_ts->kind == TYPE_PROTO);
    Vector *proto_args = proto_ts->proto_type.args;
    int proto_nargs = vector_size(proto_args);
    ASSERT(proto_nargs == nargs);

    for (int i = 0; i < nargs; i++) {
        KlrValue *arg = args[i];
        TypeSpec *param_ts = vector_at(proto_args, i);
        KlrValue *casted_arg;
        if (type_is_valist(param_ts)) {
            casted_arg = _build_valist_intf_upcast(ps, arg, param_ts->va_list.src);
        } else {
            casted_arg = _build_obj_intf_upcast(ps, arg, param_ts, "");
        }
        if (casted_arg) args[i] = casted_arg;
    }
}

/*
 * Converts the arguments passed to a parameter of type `T: Bound` to interface values.
 *
 * A generic body is emitted once and calls the methods of `T` through the bound's interface table,
 * so what it receives has to be an interface value of the bound. A caller only sees the specialized
 * signature, where `T` is already `Rect`, and finds nothing to convert. So this looks at the
 * original signature, where the parameter still is `T`.
 *
 * `origin_fn` is the function with the original signature, and `tps` owns its `T`s: the function's
 * own for a free function, the class's for a method or `__init__` of a generic class. `ir_args`
 * does not include `self`, and its converted arguments are replaced in place.
 *
 *     trait Shape { func area() int }
 *     trait Square : Shape { func side() int }
 *     class Rect : Shape { pub func area() int { return 10 } }
 *     class Unit : Square { ... }
 *
 *     func area_of[T: Shape](v T) int { return v.area() }
 *
 *     func twice[T: Shape](v T) int {
 *         return area_of(v)          // `v` is a `T`: no conversion
 *     }
 *
 *     area_of(Rect())                // class to trait: make_intf
 *     Holder[Rect](Rect())           // `__init__(_v T)` of `class Holder[T: Shape]`: make_intf
 *
 *     let shape Shape = Rect()
 *     area_of(shape)                 // already the bound's interface value: no conversion
 *
 *     let square Square = Unit()
 *     area_of(square)                // a trait inheriting the bound: upcast_intf
 *
 * A generic bound such as `T: Getter[int]` has an instance symbol, so its origin is the trait.
 */
static void try_to_build_tp_args_cast(FuncSymbol *origin_fn, Vector *tps, KlrValue **ir_args,
                                      int nargs, ParserState *ps)
{
    Vector *params = origin_fn->params;

    for (int i = 0; i < nargs; i++) {
        ArgInfo *arg_info = vector_at(params, i);
        TypeSpec *param_ts = arg_info->ts;
        if (param_ts->kind != TYPE_GENERIC_VAR) continue;

        TypeParamSymbol *tp_sym = vector_at(tps, param_ts->generic_var.index);
        if (!tp_sym) continue;

        TypeSpec *bound = vector_at(&tp_sym->bound, 0);
        if (!bound) continue;

        Symbol *bound_sym = get_symbol_by_id(bound->sym_id);
        if (bound_sym && bound_sym->kind == SYM_INSTANCE) {
            bound_sym = ((InstanceSymbol *)bound_sym)->origin;
        }
        if (!bound_sym || bound_sym->kind != SYM_TRAIT) continue;

        KlrValue *arg = ir_args[i];
        TypeSpec *arg_ts = arg->ts;
        Symbol *obj_sym = get_symbol_by_id(arg_ts->sym_id);
        if (obj_sym->kind == SYM_INSTANCE) {
            obj_sym = ((InstanceSymbol *)obj_sym)->origin;
        }

        /* a value of a type parameter or of the bound already is that interface value */
        if (obj_sym->kind == SYM_TYPE_PARAM || obj_sym == bound_sym) continue;

        int intf_index = get_intf_index(obj_sym, bound);
        if (intf_index < 0) {
            _intf_index_error(ps, arg_ts, bound, arg->loc.loc);
            continue;
        }

        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);

        if (obj_sym->kind == SYM_CLASS) {
            ir_args[i] = klr_build_make_intf(&bldr, arg, param_ts, intf_index, "");
        } else if (obj_sym->kind == SYM_TRAIT) {
            ir_args[i] = klr_build_upcast_intf(&bldr, arg, param_ts, intf_index, "");
        } else {
            UNREACHABLE();
        }
    }
}

/*
 * Converts the arguments passed to an unbounded parameter `T` of a generic class's `__init__` to
 * the class's type argument, when that is a trait: in `Foo[N](L())` the `L` value goes into a
 * slot of type `N`. The caller sees the original signature, where the parameter still is `T`,
 * so update_call_args() finds nothing to convert. A bounded `T` is left to
 * try_to_build_tp_args_cast(), whose body expects the bound's interface value.
 */
static void try_to_build_type_arg_cast(FuncSymbol *origin_fn, Vector *tps, Vector *type_args,
                                       KlrValue **ir_args, int nargs, ParserState *ps)
{
    Vector *params = origin_fn->params;

    for (int i = 0; i < nargs; i++) {
        ArgInfo *arg_info = vector_at(params, i);
        TypeSpec *param_ts = arg_info->ts;
        if (param_ts->kind != TYPE_GENERIC_VAR) continue;

        int index = param_ts->generic_var.index;
        TypeParamSymbol *tp_sym = vector_at(tps, index);
        if (!tp_sym || vector_at(&tp_sym->bound, 0)) continue;

        TypeSpec *type_arg = vector_at(type_args, index);
        if (!type_arg) continue;

        KlrValue *casted = _build_obj_intf_upcast(ps, ir_args[i], type_arg, "");
        if (casted) ir_args[i] = casted;
    }
}

static KlrValue *emit_type_call(ParserState *ps, KlrValue *callee, KlrValue *init_fn,
                                KlrValue **args, int nargs, Expr *e)
{
    TypeSpec *ret_ts = e->ts;

    KlrValue *ret = NULL;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    TypeSpec *ts = callee->ts;

    if (ts->kind == TYPE_INT) {
        ret = emit_int_call(&bldr, callee, args, nargs);
    } else if (ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16) {
        ret = emit_float_call(ps, &bldr, callee, args, nargs, e);
    } else if (type_is_str(ts)) {
        ret = emit_str_call(&bldr, args, nargs);
    } else if (type_is_range(ts)) {
        ret = emit_range_call(ps, &bldr, callee, args, nargs);
    } else if (type_is_tuple(ts)) {
        ret = emit_tuple_call(ps, &bldr, callee, args, nargs);
    } else if (type_is_list(ts)) {
        /* the variadic arguments were flattened by emit_ir_call */
        ret = emit_list_call(ps, &bldr, callee, args, nargs, ret_ts);
    } else if (ts->kind == TYPE_KLASS) {
        ASSERT(init_fn);
        log_info("emit type call for klass(klr_build_new), ts:");
        log_type_spec(ret_ts);
        ret = klr_build_new(&bldr, callee, ret_ts, "");
        SET_IR_LOC(ret, e);
        KlrValue *_args[nargs + 1];
        _args[0] = ret;
        for (int i = 0; i < nargs; i++) {
            _args[i + 1] = args[i];
        }
        TypeSpec *init_fn_ts;

        int own_init_ts = 0;

        if (init_fn->kind == KLR_VALUE_EXT_FUNC) {
            init_fn_ts = ((KlrExtFunc *)init_fn)->proto;
        } else {
            KlrFunc *func = (KlrFunc *)init_fn;
            Vector *params = vector_create_ptr();
            KlrValue *arg;
            vector_foreach(arg, &func->params) {
                if (arg == func->self) continue;
                TypeSpec *ts = arg->ts;
                vector_push_back(params, &ts);
            }
            init_fn_ts = func_type_spec(params, func->ts);
            own_init_ts = 1;
        }

        update_call_args(ps, _args + 1, nargs, init_fn_ts);

        if (own_init_ts) {
            type_spec_free(init_fn_ts);
        }

        // the `T`s of `__init__` are the class's
        Symbol *ret_sym = get_symbol_by_id(ret_ts->sym_id);
        if (ret_sym && ret_sym->kind == SYM_INSTANCE) {
            KlassSymbol *origin_kls = (KlassSymbol *)((InstanceSymbol *)ret_sym)->origin;
            FuncSymbol *origin_init = (FuncSymbol *)origin_kls->__init__;
            try_to_build_tp_args_cast(origin_init, &origin_kls->tps, _args + 1, nargs, ps);
            try_to_build_type_arg_cast(origin_init, &origin_kls->tps,
                                       ((InstanceSymbol *)ret_sym)->tp_args, _args + 1, nargs, ps);
        }

        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *_ret = klr_build_call(&bldr, init_fn, no_type_spec(), _args, nargs + 1, "");
        SET_IR_LOC(_ret, e);
    } else {
        NYI();
    }

    return ret;
}

// `self.<name>()` where self is a value of a type parameter and the method is <name>() of
// std/builtin's <trait> (the bound's own, or the automatic one, see get_func_from_tp())
static int is_type_param_auto_func(KlrValue *self, Symbol *fn, char *trait_name, char *name)
{
    if (!self->ts || self->ts->kind != TYPE_GENERIC_VAR) return 0;
    if (!fn || !str_equal(fn->name, name)) return 0;
    Symbol *trait = fn->parent;
    if (!trait || trait->kind != SYM_TRAIT || !str_equal(trait->name, trait_name)) return 0;
    Symbol *pkg = trait->parent;
    return pkg && pkg->kind == SYM_PACKAGE && !strcmp(pkg->name, "std/builtin");
}

static int is_type_param_hash(KlrValue *self, Symbol *fn)
{
    return is_type_param_auto_func(self, fn, "Hashable", "hash");
}

static int is_type_param_fmt(KlrValue *self, Symbol *fn)
{
    return is_type_param_auto_func(self, fn, "Printable", "fmt");
}

// `b.to_int()`: the @intrinsic to_int() of std/builtin's bool
static int is_bool_to_int(KlrValue *self, Symbol *fn)
{
    if (!self->ts || self->ts->kind != TYPE_BOOL) return 0;
    if (!fn || !str_equal(fn->name, "to_int")) return 0;
    Symbol *kls = fn->parent;
    if (!kls || !str_equal(kls->name, "bool")) return 0;
    Symbol *pkg = kls->parent;
    return pkg && pkg->kind == SYM_PACKAGE && !strcmp(pkg->name, "std/builtin");
}

// b.to_int() is `select %b, 1, 0`, const-copy-prop folds it once %b is a constant;
// a literal is folded here (a select needs a non-constant condition, see isel)
static KlrValue *emit_bool_to_int(ParserState *ps, KlrValue *self)
{
    TypeSpec *ts = int64_type_spec();
    if (klr_is_const(self)) {
        KlrConst *c = (KlrConst *)self;
        ASSERT(c->which == CONST_BOOL);
        return klr_const_int(c->bval ? 1 : 0, ts, MOD);
    }
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *one = klr_const_int(1, ts, MOD);
    KlrValue *zero = klr_const_int(0, ts, MOD);
    return klr_build_select(&bldr, self, one, zero, "");
}

static void emit_ir_call(ParserState *ps, Expr *exp)
{
    CallExpr *call = (CallExpr *)exp;
    Expr *lhs = call->lhs;
    Vector *args = call->args;

    // gen ir for lhs
    int fn_val = lhs->ts && lhs->ts->kind == TYPE_PROTO &&
                 (!lhs->sym || lhs->sym->kind == SYM_VAR || lhs->sym->kind == SYM_SHADOW_VAR);
    lhs->ctx = fn_val ? EXPR_CTX_LOAD : EXPR_CTX_CALL;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    KlrValue *callee = lhs->ir_val;

    /*
     * `list(a, b)`: the parser packs the variadic arguments of
     * `__init__(args ...T)` into one tuple. That `__init__` is native and takes the
     * elements flattened in the call slots, so emit the tuple's items directly:
     * building the tuple first would allocate an object that is only copied and
     * then dropped. (`tuple(...)` keeps building that tuple: it is the result.)
     */
    Vector *items = args;
    if ((callee->kind == KLR_VALUE_KLASS || callee->kind == KLR_VALUE_EXT_KLASS) &&
        type_is_list(callee->ts) && vector_size(args) == 1) {
        Expr *a0 = vector_get(args, 0);
        if (a0->kind == EXPR_TUPLE_KIND) items = ((TupleExpr *)a0)->vec;
    }

    int size = vector_size(items);
    KlrValue *ir_args[size > 0 ? size : 1];

    // gen ir for arguments
    Expr *e;
    vector_foreach(e, items) {
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        ir_args[i__] = e->ir_val;
    }

    // codegen

    KlrValue *ret;

    if (fn_val) {
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        update_call_args(ps, ir_args, size, lhs->ts);
        klr_builder_end(&bldr, ps->scope->bb);
        ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
    } else if (callee->kind == KLR_VALUE_KLASS) {
        Symbol *lhs_sym = lhs->sym;
        ASSERT(lhs_sym->kind == SYM_CLASS || lhs_sym->kind == SYM_INSTANCE);
        KlassSymbol *kls_sym = (KlassSymbol *)lhs_sym;
        if (lhs_sym->kind == SYM_INSTANCE) {
            InstanceSymbol *inst_sym = (InstanceSymbol *)lhs_sym;
            Symbol *origin = inst_sym->origin;
            kls_sym = (KlassSymbol *)origin;
        }
        Symbol *_sym = kls_sym->__init__;
        ASSERT(_sym && _sym->ir_val);
        KlrValue *init_fn = _sym->ir_val;
        ret = emit_type_call(ps, callee, init_fn, ir_args, size, exp);
    } else if (callee->kind == KLR_VALUE_EXT_KLASS) {
        Symbol *lhs_sym = lhs->sym;
        KlassSymbol *kls_sym;

        if (lhs_sym->kind == SYM_INSTANCE) {
            InstanceSymbol *inst_sym = (InstanceSymbol *)lhs_sym;
            Symbol *origin = inst_sym->origin;
            kls_sym = (KlassSymbol *)origin;
        } else {
            ASSERT(lhs_sym->kind == SYM_CLASS);
            kls_sym = (KlassSymbol *)lhs_sym;
        }

        if (!kls_sym->ir_val) {
            ASSERT(kls_sym->flags & SYM_FLAGS_EXT);
            Symbol *parent = kls_sym->parent;
            ASSERT(parent && parent->kind == SYM_PACKAGE);
            kls_sym->ir_val =
                klr_add_ext_klass(MOD, parent->name, kls_sym->instance_ts, kls_sym->name);
        }

        Symbol *_sym = kls_sym->__init__;
        ASSERT(_sym);
        if (!_sym->ir_val) {
            ASSERT(_sym->flags & SYM_FLAGS_EXT);
            ASSERT(_sym->kind == SYM_FUNC);
            FuncSymbol *func_sym = (FuncSymbol *)_sym;
            KlrExtKlass *kls_ir_val = (KlrExtKlass *)(kls_sym->ir_val);
            KlrValue *_val = klr_add_ext_method(kls_ir_val, func_sym->ret, _sym->name);
            _sym->ir_val = _val;
            ((KlrExtFunc *)_val)->proto = func_sym->ts;
        }

        KlrValue *init_fn = _sym->ir_val;
        ret = emit_type_call(ps, callee, init_fn, ir_args, size, exp);
    } else if (callee->kind == KLR_VALUE_INSN) {
        ASSERT(klr_is_local(callee));
        Symbol *sym = exp->arg;
        // if (sym) {
        ASSERT(sym && sym->kind == SYM_FUNC && str_equal(sym->name, "__call__"));
        ASSERT(sym->ir_val);
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *_ir_args[size + 1];
        _ir_args[0] = callee;
        for (int i = 0; i < size; i++) {
            _ir_args[i + 1] = ir_args[i];
        }
        ret = klr_build_call(&bldr, sym->ir_val, exp->ts, _ir_args, size + 1, "");
        // } else {
        //     ASSERT(type_is_proto(callee->ts));
        //     KlrBuilder bldr;
        //     klr_builder_end(&bldr, ps->scope->bb);
        //     ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
        // }

    } else if (callee->kind == KLR_VALUE_GLOBAL) {
        ASSERT(klr_is_global(callee));
        Symbol *sym = exp->arg;
        // if (sym) {
        ASSERT(sym && sym->kind == SYM_FUNC && str_equal(sym->name, "__call__"));
        ASSERT(sym->ir_val);
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *_ir_args[size + 1];
        _ir_args[0] = klr_build_get_global(&bldr, callee);
        for (int i = 0; i < size; i++) {
            _ir_args[i + 1] = ir_args[i];
        }
        ret = klr_build_call(&bldr, sym->ir_val, exp->ts, _ir_args, size + 1, "");
        // } else {
        //     ASSERT(type_is_proto(callee->ts));
        //     KlrBuilder bldr;
        //     klr_builder_end(&bldr, ps->scope->bb);
        //     ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
        // }
    } else {
        // normal call, try to build interface cast;
        // a call through a function value, e.g. `cb(v)`, lands here as well
        update_call_args(ps, ir_args, size, lhs->ts);

        Symbol *lhs_sym = lhs->sym;
        if (lhs_sym->kind == SYM_FUNC) {
            /*
             * Try to build type arguments cast against the signature that still has `T`. A method
             * of a generic class instance has an original function, and its `T`s are the class's.
             * Any other function is its own original, and its `T`s are its own.
             *
             *     class Holder[T: Shape] { pub func set(v T) { ... } }
             *     func area_of[T: Shape](v T) int { ... }
             *
             *     holder.set(Rect())    // `holder` is a Holder[Rect]: `Holder.set`, Holder's `T`
             *     area_of(Rect())       // `area_of`, its own `T`
             */
            FuncSymbol *fn_sym = (FuncSymbol *)lhs_sym;
            FuncSymbol *generic_fn = fn_sym;
            Vector *tps = &fn_sym->tps;

            FuncSymbol *origin_fn = fn_sym->origin;
            if (origin_fn) {
                Symbol *_parent = lhs_sym->parent;
                ASSERT(_parent && _parent->kind == SYM_INSTANCE);
                InstanceSymbol *inst = (InstanceSymbol *)_parent;
                KlassSymbol *origin_kls = (KlassSymbol *)inst->origin;
                generic_fn = origin_fn;
                tps = &origin_kls->tps;
            }

            try_to_build_tp_args_cast(generic_fn, tps, ir_args, size, ps);
        }

        KlrValue *self = lhs->arg;
        if (self) {
            if (self->kind == KLR_VALUE_EXT_MODULE) {
                // module function call, e.g. math.sin()
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
            } else if (self->kind == KLR_VALUE_KLASS || self->kind == KLR_VALUE_EXT_KLASS) {
                // Foo.hello(), static method call
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
            } else if (size == 0 && is_type_param_hash(self, lhs->sym)) {
                // t.hash() on a value of a type parameter: the value carries the itable
                // of its bound (or none), not Hashable's, so OP_HASH calls the hash
                // slot of its own type instead of an interface call
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_hash(&bldr, self, "");
            } else if (size == 0 && is_bool_to_int(self, lhs->sym)) {
                ret = emit_bool_to_int(ps, self);
            } else if (size == 1 && is_type_param_fmt(self, lhs->sym)) {
                // t.fmt(f) on a value of a type parameter: OP_FMT calls the fmt slot of
                // its own type, the same as t.hash() above
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_fmt(&bldr, self, ir_args[0]);
            } else {
                // method call
                KlrValue *_args[size + 1];
                _args[0] = self;
                for (int i = 0; i < size; i++) {
                    _args[i + 1] = ir_args[i];
                }
                size += 1;
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_call(&bldr, callee, exp->ts, _args, size, "");
            }
        } else {
            Symbol *parent = lhs->sym->parent;
            if (parent && parent->kind == SYM_CLASS) {
                FuncSymbol *cur_fn = get_current_function(ps);
                ASSERT(cur_fn->parent == parent);
                // method call
                KlrValue *_args[size + 1];
                _args[0] = METHOD_SELF;
                for (int i = 0; i < size; i++) {
                    _args[i + 1] = ir_args[i];
                }
                size += 1;
                KlrBuilder bldr;
                klr_builder_end(&bldr, ps->scope->bb);
                ret = klr_build_call(&bldr, callee, exp->ts, _args, size, "");
            } else if (!parent || parent->kind == SYM_PACKAGE) {
                if (!strcmp(lhs_sym->name, "print_intern") &&
                    !strcmp(lhs_sym->path, "std/prelude")) {
                    KlrBuilder bldr;
                    klr_builder_end(&bldr, ps->scope->bb);
                    ret = klr_build_print(&bldr, ir_args, size);
                } else {
                    // If it is len() call, try to build a OP_LEN instruction.
                    if (str_equal(lhs_sym->name, "len") && size == 1) {
                        KlrBuilder bldr;
                        klr_builder_end(&bldr, ps->scope->bb);
                        ret = klr_build_len(&bldr, ir_args[0], "");
                    } else if (str_equal(lhs_sym->name, "hash") && size == 1 && lhs_sym->path &&
                               !strcmp(lhs_sym->path, "std/builtin")) {
                        // the builtin hash(): OP_HASH calls the value's own hash slot
                        KlrBuilder bldr;
                        klr_builder_end(&bldr, ps->scope->bb);
                        ret = klr_build_hash(&bldr, ir_args[0], "");
                    } else {
                        KlrBuilder bldr;
                        klr_builder_end(&bldr, ps->scope->bb);
                        ret = klr_build_call(&bldr, callee, exp->ts, ir_args, size, "");
                    }
                }
            } else {
                UNREACHABLE();
            }
        }
    }

    if (exp->tp_args) {
        ASSERT(ret->kind == KLR_VALUE_INSN && ((KlrInsn *)ret)->code == OP_IR_CALL);
        ((KlrInsn *)ret)->tp_args = exp->tp_args;
    }

    SET_IR_LOC(ret, exp);
    exp->ir_val = ret;
}

/* field of an external class: accessed by its index like a local one */
static KlrValue *get_ext_field_ir_value(Symbol *fld_sym)
{
    if (!fld_sym->ir_val) {
        ASSERT(fld_sym->flags & SYM_FLAGS_EXT);
        VarSymbol *var = (VarSymbol *)fld_sym;
        fld_sym->ir_val = klr_new_ext_field(fld_sym->ts, fld_sym->name, var->index);
    }
    return fld_sym->ir_val;
}

static KlrValue *get_field_ir_value(TypeSpec *ts, char *name)
{
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (sym->kind == SYM_INSTANCE) {
        sym = ((InstanceSymbol *)sym)->origin;
    }
    ASSERT(sym->kind == SYM_CLASS);

    Symbol *field = stbl_get(((KlassSymbol *)sym)->stbl, name);
    ASSERT(field && field->kind == SYM_VAR);
    if (sym->flags & SYM_FLAGS_EXT) {
        return get_ext_field_ir_value(field);
    }
    ASSERT(field->ir_val);
    return field->ir_val;
}

static KlrValue *build_get_field(TypeSpec *ts, char *name, KlrBuilder *bldr, KlrValue *val,
                                 TypeSpec *field_ts, ParserState *ps)
{
    KlrValue *field = get_field_ir_value(ts, name);
    return klr_build_get_field(bldr, val, field, field_ts, "");
}

static KlrValue *get_ext_global_value(char *name, Symbol *sym, ParserState *ps)
{
    ASSERT(sym->kind == SYM_PACKAGE);
    PkgSymbol *pkg = (PkgSymbol *)sym;
    Symbol *var_sym = stbl_get(pkg->stbl, name);
    ASSERT(var_sym->kind == SYM_VAR);
    VarSymbol *var = (VarSymbol *)var_sym;
    if (!var->ir_val) {
        KlrValue *val;
        if (var->flags & SYM_FLAGS_CONST) {
            val = _add_literal(ps, var->lit);
        } else {
            val = klr_add_ext_global(MOD, pkg->name, var->ts, var->name);
        }
        var->ir_val = val;
    }
    return var->ir_val;
}

static KlrValue *get_class_method(ParserState *ps, Symbol *sym)
{
    if (sym->ir_val) return sym->ir_val;

    ASSERT(sym->kind == SYM_FUNC);
    Symbol *owner = sym->parent;
    ASSERT(owner && owner->kind == SYM_CLASS);
    ASSERT(owner->flags & SYM_FLAGS_EXT);

    KlassSymbol *klass = (KlassSymbol *)owner;
    if (!klass->ir_val) {
        klass->ir_val = klr_add_ext_klass(MOD, klass->path, klass->instance_ts, klass->name);
    }

    ASSERT(klass->ir_val->kind == KLR_VALUE_EXT_KLASS);

    sym->ir_val =
        klr_add_ext_method((KlrExtKlass *)klass->ir_val, ((FuncSymbol *)sym)->ret, sym->name);
    return sym->ir_val;
}

static KlrValue *get_callable(ParserState *ps, Symbol *sym)
{
    if (sym->ir_val) {
        if (klr_is_extfunc(sym->ir_val) && !((KlrExtFunc *)sym->ir_val)->proto) {
            ((KlrExtFunc *)sym->ir_val)->proto = sym->ts;
        }
        return sym->ir_val;
    }
    // SYM_INHERITED: a base trait's method inherited by `sym->parent`. The parent is the
    // receiver's static type, so it owns the interface slots that must be used.
    ASSERT(sym->kind == SYM_FUNC || sym->kind == SYM_INHERITED);
    Symbol *owner = sym->parent;
    ASSERT(owner);
    if (owner->kind == SYM_INSTANCE) {
        ASSERT(sym->kind == SYM_FUNC);
        InstanceSymbol *inst = (InstanceSymbol *)owner;
        Symbol *origin = inst->origin;

        if (!(origin->flags & SYM_FLAGS_EXT)) {
            Symbol *method = stbl_get(origin->stbl, sym->name);
            ASSERT(method && method->ir_val);
            sym->ir_val = method->ir_val;
        } else {
            Symbol *parent = origin->parent;
            ASSERT(parent && parent->kind == SYM_PACKAGE);
            if (origin->kind == SYM_CLASS) {
                if (!owner->ir_val) {
                    // the ext klass container is shared by all instances of the  origin,
                    // so it must carry the origin class type, not the type of whichever
                    // instance happens to create it first
                    owner->ir_val = klr_add_ext_klass(
                        MOD, parent->name, ((KlassSymbol *)origin)->instance_ts, origin->name);
                }
                ASSERT(owner->ir_val->kind == KLR_VALUE_EXT_KLASS);
                sym->ir_val = klr_add_ext_method((KlrExtKlass *)owner->ir_val,
                                                 ((FuncSymbol *)sym)->ret, sym->name);
            } else {
                ASSERT(origin->kind == SYM_TRAIT);
                if (!owner->ir_val) {
                    owner->ir_val = klr_add_ext_trait(
                        MOD, parent->name, ((KlassSymbol *)origin)->instance_ts, owner->name);
                    _add_instance_used_intf_to_trait((KlrExtTrait *)owner->ir_val, inst);
                }
                ASSERT(owner->ir_val->kind == KLR_VALUE_EXT_TRAIT);
                sym->ir_val = klr_get_ext_intf((KlrExtTrait *)owner->ir_val, sym->name);
            }
        }
    } else if (owner->kind == SYM_CLASS) {
        return get_class_method(ps, sym);
    } else if (owner->kind == SYM_PACKAGE) {
        ASSERT(sym->kind == SYM_FUNC);
        ASSERT(owner->ir_val && owner->ir_val->kind == KLR_VALUE_EXT_MODULE);
        sym->ir_val = klr_add_ext_func(MOD, owner->name, ((FuncSymbol *)sym)->ret, sym->name);
        ((KlrExtFunc *)sym->ir_val)->proto = sym->ts;
    } else {
        // For a local trait all slots are created up-front by _add_trait(), which also
        // caches them on the symbols, so only external traits can reach here.
        ASSERT(owner->kind == SYM_TRAIT && (owner->flags & SYM_FLAGS_EXT));
        sym->ir_val = klr_get_ext_intf(_get_ext_trait(ps, (KlassSymbol *)owner), sym->name);
    }
    ASSERT(sym->ir_val);
    return sym->ir_val;
}

static void emit_ir_dot(ParserState *ps, Expr *exp)
{
    DotExpr *dot = (DotExpr *)exp;
    int opt_or_bang = dot->opt_or_bang;

    /* `A.MEMBER` is an int64 constant, the enum is gone in the IR */
    if (exp->sym && exp->sym->kind == SYM_ENUM) {
        EnumMemberSym *item;
        vector_foreach_ptr(item, &((EnumSymbol *)exp->sym)->members) {
            if (str_equal(item->name, dot->id.name)) {
                exp->ir_val = klr_const_int((uint64_t)item->val, int64_type_spec(), MOD);
                SET_IR_LOC(exp->ir_val, exp);
                return;
            }
        }
        UNREACHABLE();
    }

    Expr *lhs = dot->lhs;
    lhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    TypeSpec *lhs_ts = lhs->ir_val->ts;
    if (lhs_ts && type_is_optional(lhs_ts)) {
        if (opt_or_bang == DOT_BANG) {
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);
            TypeSpec *src_ts = lhs_ts->opt.src;
            KlrValue *v = klr_build_cast(&bldr, lhs->ir_val, src_ts, "");
            SET_IR_LOC(v, lhs);
            lhs->ir_val = v;
        }
    }

    // for `expr!.field` the member is resolved against the unwrapped type:
    // lhs->ts is still 'T?' (its sym_id is -1), which build_get_field can't
    // use to look up the class symbol
    TypeSpec *obj_ts = lhs->ts;
    if (opt_or_bang == DOT_BANG && obj_ts && type_is_optional(obj_ts)) {
        obj_ts = obj_ts->opt.src;
    }

    Symbol *sym = exp->sym;
    if (sym->kind == SYM_FUNC) {
        if (exp->ctx == EXPR_CTX_CALL) {
            exp->ir_val = get_callable(ps, sym);
            // use expr's arg to save the lhs's ir_val, so that we can use it in emit_ir_call
            exp->arg = lhs->ir_val;
        } else if (exp->ctx == EXPR_CTX_LOAD) {
            if (lhs->ir_val->kind == KLR_VALUE_EXT_MODULE) {
                exp->ir_val = get_callable(ps, sym);
                return;
            }
            KlrValue *fn_ir_val;
            if (!sym->ir_val) {
                ASSERT(sym->flags & SYM_FLAGS_EXT);
                Symbol *_sym = sym->parent;
                ASSERT(_sym->kind == SYM_CLASS);
                KlassSymbol *kls_sym = (KlassSymbol *)_sym;
                KlrValue *_val = kls_sym->ir_val;
                ASSERT(_val && _val->kind == KLR_VALUE_EXT_KLASS);
                KlrExtKlass *ext_kls = (KlrExtKlass *)_val;
                fn_ir_val = klr_add_ext_method(ext_kls, ((FuncSymbol *)sym)->ret, sym->name);
            } else {
                fn_ir_val = sym->ir_val;
            }
            NYI();
            // gen a closure for method
            // KlrBuilder bldr;
            // klr_builder_end(&bldr, ps->scope->bb);
            // KlrValue *closure = klr_build_closure(&bldr, fn_ir_val, lhs->ir_val, "");
            // klr_set_loc(closure, ps->filename, exp->loc);
            // exp->ir_val = closure;
        } else {
            UNREACHABLE();
        }
        return;
    }

    if (sym->kind == SYM_CLASS) {
        if (!sym->ir_val) {
            Symbol *parent = sym->parent;
            ASSERT(parent && parent->kind == SYM_PACKAGE);
            KlrValue *_val = parent->ir_val;
            ASSERT(_val && _val->kind == KLR_VALUE_EXT_MODULE);
            KlrExtModule *ext_mod = (KlrExtModule *)_val;
            exp->ir_val =
                klr_add_ext_klass(MOD, parent->name, ((KlassSymbol *)sym)->instance_ts, sym->name);
            sym->ir_val = exp->ir_val;
        } else {
            exp->ir_val = sym->ir_val;
        }
        return;
    }

    if (sym->kind == SYM_INHERITED) {
        if (exp->ctx == EXPR_CTX_CALL) {
            // `sym->parent` is the trait that inherits the method, i.e. the receiver's
            // static type, whose method order defines the runtime itable slots. Using
            // the declaring base trait instead would take a slot from the base's own
            // (shorter) slot table and silently call the wrong method.
            exp->ir_val = get_callable(ps, sym);
            // use expr's arg to save the lhs's ir_val, so that we can use it in emit_ir_call
            exp->arg = lhs->ir_val;
        } else {
            UNREACHABLE();
        }
        return;
    }

    ASSERT(sym->kind == SYM_VAR);

    if (exp->ctx == EXPR_CTX_LOAD) {
        KlrValue *lhs_val = lhs->ir_val;
        if (lhs_val->kind == KLR_VALUE_EXT_MODULE) {
            // load global from external module
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);
            KlrValue *global_val = get_ext_global_value(dot->id.name, lhs->sym, ps);
            KlrValue *val;
            if (klr_is_const(global_val)) {
                val = copy_if_bytes(ps, &bldr, global_val);
            } else {
                val = klr_build_get_global(&bldr, global_val);
            }
            SET_IR_LOC(val, exp);
            exp->ir_val = val;
        } else {
            // load field
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);
            KlrValue *obj = lhs_val;
            if (klr_is_const(obj)) {
                /*
                 * get_field needs a reg/param object: put the constant into a
                 * readonly temporary local first, as a `let` binding does.
                 * Folding the field read is the optimizer's job.
                 */
                KlrValue *tmp = klr_build_local(&bldr, obj->ts, "");
                klr_build_move(&bldr, tmp, obj);
                obj = tmp;
            }
            KlrValue *val = build_get_field(obj_ts, dot->id.name, &bldr, obj, exp->ts, ps);
            SET_IR_LOC(val, exp);
            exp->ir_val = val;
        }
    } else if (exp->ctx == EXPR_CTX_LOAD_STORE) {
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        exp->arg = lhs->ir_val;
        exp->ir_val = build_get_field(obj_ts, dot->id.name, &bldr, lhs->ir_val, exp->ts, ps);
    } else {
        // store field
        ASSERT(exp->ctx == EXPR_CTX_STORE);
        Symbol *lhs_ts_sym = get_symbol_by_id(obj_ts->sym_id);
        if (lhs_ts_sym->kind == SYM_CLASS || lhs_ts_sym->kind == SYM_INSTANCE) {
            exp->ir_val = get_field_ir_value(obj_ts, dot->id.name);
        } else if (lhs_ts_sym->kind == SYM_PACKAGE) {
            // store global from external module
            exp->ir_val = get_ext_global_value(dot->id.name, lhs_ts_sym, ps);
        } else {
            UNREACHABLE();
        }
        // exp->ir_val = sym->ir_val;
    }
}

static void emit_ir_index(ParserState *ps, Expr *exp)
{
    IndexExpr *index = (IndexExpr *)exp;
    Expr *lhs = index->lhs;
    Vector *vec = index->vec;

    // `obj.method[T](...)` / `pkg.func[T](...)`: the dot is the callee of the call, visit it as
    // one so that it keeps `obj` / `pkg` for the call. Loaded, a method would be a closure.
    int dot_callee = lhs->kind == EXPR_DOT_KIND && lhs->ts && lhs->ts->kind == TYPE_PROTO &&
                     exp->ctx == EXPR_CTX_CALL;

    lhs->ctx = EXPR_CTX_LOAD;
    if (dot_callee) lhs->ctx = EXPR_CTX_CALL;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    if (lhs->ts->kind == TYPE_TYPE) {
        // type index, e.g. list[int]
        emit_ir_type(ps, exp);
        return;
    }

    if (lhs->ts->kind == TYPE_PROTO) {
        if (dot_callee) {
            // the call reads the receiver from here, as from a dot callee
            exp->arg = lhs->arg;
            if (exp->sym == lhs->sym) {
                exp->ir_val = lhs->ir_val;
                return;
            }
        }

        // assign function's KlrValue to expr's ir_val
        Symbol *_sym = exp->sym;
        if (_sym->kind == SYM_INSTANCE_FUNC) {
            FuncSymbol *origin = ((InstanceFuncSymbol *)_sym)->origin;
            ASSERT(origin->kind == SYM_FUNC);
            exp->ir_val = origin->ir_val;
        } else {
            // `max[int64]` is routed to the external specialized function `max_int64`
            if (!_sym->ir_val) {
                ASSERT(_sym->kind == SYM_FUNC && (_sym->flags & SYM_FLAGS_EXT));
                FuncSymbol *func_sym = (FuncSymbol *)_sym;
                Symbol *parent = _sym->parent;
                ASSERT(parent && parent->kind == SYM_PACKAGE);
                _sym->ir_val = klr_add_ext_func(MOD, parent->name, func_sym->ret, _sym->name);
                ((KlrExtFunc *)_sym->ir_val)->proto = func_sym->ts;
            }
            exp->ir_val = _sym->ir_val;
        }
        ASSERT(exp->ir_val);
        return;
    }

    if (exp->ctx == EXPR_CTX_LOAD_STORE) {
        // compound assignment target: load the element once for the operation and
        // keep a store handle (obj + index) so the result is written back without
        // re-evaluating the object or the index
        /* parse_index rejects multi-index and slice targets before this point */
        ASSERT(vector_size(vec) == 1);
        Expr *e = vector_at(vec, 0);
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;

        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *item = klr_build_seq_get(&bldr, lhs->ir_val, e->ir_val, exp->ts, "");
        SET_IR_LOC(item, exp);
        exp->ir_val = item;
        exp->arg = klr_new_index(&bldr, lhs->ir_val, e->ir_val, KLR_SEQ_SET);
        return;
    }

    /* the index result is the callee of a call: load it here, `emit_ir_call` emits
       the call itself. The generic function index (`max[int64](...)`) already
       returned above, so only a plain element load is left. */
    if (exp->ctx == EXPR_CTX_CALL) exp->ctx = EXPR_CTX_LOAD;

    if (vector_size(vec) == 1) {
        Expr *e = vector_at(vec, 0);
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        KlrValue *ir_val = e->ir_val;

        KlrValue *item;
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);

        if (type_is_seq(lhs->ts)) {
            // sequence index
            if (exp->ctx == EXPR_CTX_LOAD) {
                if (type_is_int(ir_val->ts)) {
                    item = klr_build_seq_get(&bldr, lhs->ir_val, ir_val, exp->ts, "");
                } else {
                    ASSERT(type_is_slice(ir_val->ts));
                    item = klr_build_slice_get(&bldr, lhs->ir_val, ir_val, lhs->ts, "");
                }
            } else {
                if (type_is_int(ir_val->ts)) {
                    item = klr_new_index(&bldr, lhs->ir_val, ir_val, KLR_SEQ_SET);
                } else {
                    ASSERT(type_is_slice(ir_val->ts));
                    item = klr_new_index(&bldr, lhs->ir_val, ir_val, KLR_SLICE_SET);
                }
            }
        } else if (type_is_map(lhs->ts)) {
            // map index
            if (exp->ctx == EXPR_CTX_LOAD) {
                item = klr_build_seq_get(&bldr, lhs->ir_val, ir_val, exp->ts, "");
            } else {
                item = klr_new_index(&bldr, lhs->ir_val, ir_val, KLR_SEQ_SET);
            }
        } else {
            if (exp->ctx == EXPR_CTX_LOAD) {
                item = klr_build_seq_get(&bldr, lhs->ir_val, ir_val, exp->ts, "");
            } else {
                item = klr_new_index(&bldr, lhs->ir_val, ir_val, KLR_SEQ_SET);
            }
        }

        SET_IR_LOC(item, exp);
        exp->ir_val = item;
        return;
    }

    // multi-dimensional index or slice
    NYI();
}

static void emit_ir_slice(ParserState *ps, Expr *exp)
{
    SliceExpr *slice = (SliceExpr *)exp;

    int konst = 1;

    Expr *e = slice->start;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;
    if (!klr_is_const(e->ir_val)) konst = 0;

    e = slice->end;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;
    if (!klr_is_const(e->ir_val)) konst = 0;

    e = slice->step;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;
    if (!klr_is_const(e->ir_val)) konst = 0;

    KlrValue *ret;

    KlrValue *args[3] = { slice->start->ir_val, slice->end->ir_val, slice->step->ir_val };

    if (konst) {
        exp->ir_val = klr_const_slice(args, exp->ts, MOD);
    } else {
        /* `a[i:j]` is `slice(i, j, s)`: build it the way any class is built, with
         * `new` + `__init__`. There is no call expression to take the callee from,
         * so look `__init__` up in the class scope -- the `__init__` cache is only
         * filled by a `slice(...)` call the parser resolved, which need not exist
         * in this module. */
        Symbol *kls_sym = get_symbol_by_id(exp->ts->sym_id);
        ASSERT(kls_sym && kls_sym->kind == SYM_CLASS);
        Symbol *init_sym = stbl_get(kls_sym->stbl, "__init__");
        ASSERT(init_sym);
        KlrValue *init_fn = get_callable(ps, init_sym);
        if (klr_is_extfunc(init_fn)) ((KlrExtFunc *)init_fn)->proto = init_sym->ts;
        ASSERT(kls_sym->ir_val);
        exp->ir_val = emit_type_call(ps, kls_sym->ir_val, init_fn, args, 3, exp);
    }
}

static OpCode get_binary_op_code(BiOpKind op)
{
    switch (op) {
        case BINARY_ADD:
            return OP_BINARY_ADD;
        case BINARY_SUB:
            return OP_BINARY_SUB;
        case BINARY_MUL:
            return OP_BINARY_MUL;
        case BINARY_DIV:
            return OP_BINARY_DIV;
        case BINARY_MOD:
            return OP_BINARY_MOD;
        case BINARY_SHL:
            return OP_BINARY_SHL;
        case BINARY_SHR:
            return OP_BINARY_SHR;
        case BINARY_BIT_AND:
            return OP_BINARY_AND;
        case BINARY_BIT_OR:
            return OP_BINARY_OR;
        case BINARY_BIT_XOR:
            return OP_BINARY_XOR;
        case BINARY_GT:
            return OP_BINARY_GT;
        case BINARY_GE:
            return OP_BINARY_GE;
        case BINARY_LT:
            return OP_BINARY_LT;
        case BINARY_LE:
            return OP_BINARY_LE;
        case BINARY_EQ:
            return OP_BINARY_EQ;
        case BINARY_NEQ:
            return OP_BINARY_NE;
        case BINARY_AND:
            return OP_LAND;
        case BINARY_OR:
            return OP_LOR;
        default:
            UNREACHABLE();
    }
}

static char *get_binary_op_name(BiOpKind op)
{
    switch (op) {
        case BINARY_ADD:
            return "add";
        case BINARY_SUB:
            return "sub";
        case BINARY_MUL:
            return "mul";
        case BINARY_DIV:
            return "div";
        case BINARY_MOD:
            return "mod";
        case BINARY_SHL:
            return "shl";
        case BINARY_SHR:
            return "shr";
        case BINARY_BIT_AND:
            return "and";
        case BINARY_BIT_OR:
            return "or";
        case BINARY_BIT_XOR:
            return "xor";
        case BINARY_GT:
            return "gt";
        case BINARY_GE:
            return "ge";
        case BINARY_LT:
            return "lt";
        case BINARY_LE:
            return "le";
        case BINARY_EQ:
            return "eq";
        case BINARY_NEQ:
            return "neq";
        case BINARY_AND:
            return "and";
        case BINARY_OR:
            return "or";
        default:
            UNREACHABLE();
            return "";
    }
}

/*
 * Lower logical '&&' / '||' to a short-circuiting CFG diamond.
 *
 * Both operands are bool after type checking (klr_build_jmp_cond requires a
 * bool cond, and emit_ir_if_stmt feeds cond->ir_val directly with no cast).
 * The result is a mutable local initialized to the lhs; the rhs is evaluated
 * in a separate block ONLY on the non-short-circuiting path and moved into the
 * result there. The existing SSA construction pass inserts the phi at the join
 * block (end_bb has two predecessors and the result local has def_count == 2).
 *
 *   a && b : a true  -> eval b, result = b ; a false -> result = a (false)
 *   a || b : a true  -> result = a (true)  ; a false -> eval b, result = b
 */
static void emit_ir_logical(ParserState *ps, Expr *exp, BiOpKind op)
{
    KlrValue *fn = CURRENT_FUNC;
    BinaryExpr *bin = (BinaryExpr *)exp;
    Expr *lhs = bin->lhs;
    Expr *rhs = bin->rhs;
    char *tag = (op == BINARY_AND) ? "land" : "lor";

    /* 1) evaluate lhs in the current block (bool) */
    lhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    /*
     * Constant-fold a compile-time-bool lhs. This preserves short-circuit
     * semantics (the rhs is skipped when the lhs already decides the result)
     * and, crucially, avoids emitting a conditional branch on a constant,
     * which the instruction selector cannot handle.
     *   false && x -> false       true  && x -> x
     *   true  || x -> true        false || x -> x
     */
    if (lhs->ir_val->kind == KLR_VALUE_CONST && ((KlrConst *)lhs->ir_val)->which == CONST_BOOL) {
        int lv = ((KlrConst *)lhs->ir_val)->bval;
        int decides = (op == BINARY_AND) ? !lv : lv;
        if (!decides) {
            /* lhs does not decide: the result is exactly the rhs */
            rhs->ctx = EXPR_CTX_LOAD;
            emit_ir_visit_expr(ps, rhs);
            if (!rhs->ir_val) return;
            exp->ts = bool_type_spec();
            exp->ir_val = rhs->ir_val;
        } else {
            /* lhs alone decides: rhs is never evaluated */
            exp->ts = bool_type_spec();
            exp->ir_val = lhs->ir_val;
        }
        SET_IR_LOC(exp->ir_val, exp);
        return;
    }

    KlrBasicBlock *rhs_bb = klr_append_block(fn, "logical-rhs");
    KlrBasicBlock *end_bb = klr_append_block(fn, "logical-end");

    /* 2) result local, tentatively initialized with lhs */
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *result = klr_build_local_var(&bldr, bool_type_spec(), tag);
    klr_build_move(&bldr, result, lhs->ir_val);

    /* 3) branch: '&&' evaluates rhs when true; '||' evaluates rhs when false */
    if (op == BINARY_AND) {
        klr_build_jmp_cond(&bldr, lhs->ir_val, rhs_bb, end_bb);
    } else {
        klr_build_jmp_cond(&bldr, lhs->ir_val, end_bb, rhs_bb);
    }

    /* 4) rhs block: evaluate rhs (may create/switch blocks, so re-read bb) */
    ps->scope->bb = rhs_bb;
    rhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, rhs);
    if (!rhs->ir_val) return;

    KlrBuilder b2;
    klr_builder_end(&b2, ps->scope->bb);
    klr_build_move(&b2, result, rhs->ir_val);
    klr_build_jmp(&b2, end_bb);

    /* 5) join: subsequent IR attaches to end_bb; SSA inserts the phi here */
    ps->scope->bb = end_bb;
    exp->ts = bool_type_spec();
    exp->ir_val = result;
    SET_IR_LOC(result, exp);
}

/* bfloat16 is a numeric type too: its operators in number.kl take and return float64,
 * exactly like the other narrow floats. */
static int type_is_number(TypeSpec *ts)
{
    return ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16;
}

/*
 * The type the operands of a number operator are converted to, as declared in number.kl: the result
 * type of an arithmetic operator, the parameter type of a comparison, whose result is a bool.
 *
 *     pub class uint8 : Comparable[int64] & ToString {
 *         pub func __sub__(rhs int64) int64 {}
 *         pub func __lt__(rhs int64) bool {}
 *     }
 *
 *     uint8(1) - uint8(2)    // both operands are cast to int64, the result is -1
 *     uint8(1) < int8(-1)    // both operands are cast to int64, the result is false
 */
static TypeSpec *number_operand_type(Expr *exp, Expr *lhs, BiOpKind op)
{
    if (type_is_number(exp->ts)) return exp->ts;

    if (!type_is_number(lhs->ts) || op < BINARY_GT || op > BINARY_NEQ) return NULL;

    KlassSymbol *kls = (KlassSymbol *)get_symbol_by_id(lhs->ts->sym_id);
    /* the comparison methods of a number type all take the same parameter type */
    FuncSymbol *fn = (FuncSymbol *)stbl_get(kls->stbl, "__eq__");
    ArgInfo *arg_info = vector_get(fn->params, 0);

    return arg_info->ts;
}

static KlrValue *cast_number_operand(KlrBuilder *bldr, KlrValue *val, TypeSpec *operand_ts)
{
    if (!operand_ts || val->ts == operand_ts) return val;

    if (val->ts->kind == TYPE_BFLOAT16 && operand_ts->kind == TYPE_FLOAT) {
        return klr_build_cast(bldr, val, operand_ts, "");
    }

    if (val->ts->kind != operand_ts->kind) return val;

    return klr_build_cast(bldr, val, operand_ts, "");
}

static KlrValue *emit_ir_binary_values(ParserState *ps, Expr *exp, KlrValue *lhs_val,
                                       KlrValue *rhs_val)
{
    BinaryExpr *bin = (BinaryExpr *)exp;
    BiOpKind op = bin->op;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    TypeSpec *operand_ts = number_operand_type(exp, bin->lhs, op);
    KlrValue *cast_lhs = cast_number_operand(&bldr, lhs_val, operand_ts);
    KlrValue *cast_rhs = cast_number_operand(&bldr, rhs_val, operand_ts);

    KlrValue *res;
    if (op >= BINARY_GT && op <= BINARY_NEQ) {
        res = klr_build_cmp(&bldr, cast_lhs, cast_rhs, get_binary_op_code(op), "");
    } else {
        res = klr_build_binary(&bldr, cast_lhs, cast_rhs, get_binary_op_code(op), "",
                               get_binary_op_name(op));
    }

    if (exp->ts) res->ts = exp->ts;
    ASSERT(res->ts);
    SET_IR_LOC(res, exp);
    return res;
}

static void emit_ir_binary(ParserState *ps, Expr *exp)
{
    BinaryExpr *bin = (BinaryExpr *)exp;
    BiOpKind op = bin->op;
    Expr *lhs = bin->lhs;
    Expr *rhs = bin->rhs;

    /* logical operators short-circuit; lower them to a CFG diamond */
    if (op == BINARY_AND || op == BINARY_OR) {
        emit_ir_logical(ps, exp, op);
        return;
    }

    lhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    rhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, rhs);
    if (!rhs->ir_val) return;

    exp->ir_val = emit_ir_binary_values(ps, exp, lhs->ir_val, rhs->ir_val);
}

static void emit_ir_unary(ParserState *ps, Expr *exp)
{
    UnaryExpr *unary = (UnaryExpr *)exp;
    UnOpKind op = unary->op;

    Expr *e = unary->exp;
    e->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;

    KlrValue *res = NULL;
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    /* '-' and '~' work on the return type of `__neg__` / `__bitnot__` (std/builtin/number.kl):
     * int8 and uint8 -> int64, float32 -> float64, so the operand is cast to it first */
    TypeSpec *operand_ts = type_is_number(exp->ts) ? exp->ts : NULL;

    switch (op) {
        case UNARY_PLUS: {
            // unary plus is a no-op, just return the value
            res = e->ir_val;
            break;
        }
        case UNARY_NEG: {
            KlrValue *val = cast_number_operand(&bldr, e->ir_val, operand_ts);
            res = klr_build_unary(&bldr, val, OP_UNARY_NEG, "", "neg");
            break;
        }
        case UNARY_BIT_NOT: {
            KlrValue *val = cast_number_operand(&bldr, e->ir_val, operand_ts);
            res = klr_build_unary(&bldr, val, OP_UNARY_NOT, "", "bit_not");
            break;
        }
        case UNARY_NOT: {
            // '!' on a comparison is folded by the optimizer (const-copy-prop), see fold_lnot()
            res = klr_build_unary(&bldr, e->ir_val, OP_LNOT, "", "not");
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    /* a user class / trait / type parameter operand keeps its own type, but the result is the
     * return type of __neg__ / __bitnot__ (e.g. Point.__neg__() Point, Counter.__neg__() int) */
    if (exp->ts) res->ts = exp->ts;

    exp->ir_val = res;
    SET_IR_LOC(res, exp);
}

/* The type argument `index` of the list or dict instance `ts`, or NULL. */
static TypeSpec *literal_type_arg(TypeSpec *ts, int index)
{
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym || sym->kind != SYM_INSTANCE) return NULL;
    Vector *args = ((InstanceSymbol *)sym)->tp_args;
    if (!args || vector_size(args) <= index) return NULL;
    return vector_get(args, index);
}

/* An item of a new list or dict literal stored as `elem_ts`: a class value for a trait
 * element (e.g. `[L()]` as a list[N]) is converted like an assignment to a variable. */
static KlrValue *literal_item(ParserState *ps, KlrValue *val, TypeSpec *elem_ts)
{
    if (!elem_ts) return val;
    KlrValue *casted = _build_obj_intf_upcast(ps, val, elem_ts, "");
    return casted ? casted : val;
}

static void emit_ir_list(ParserState *ps, Expr *exp)
{
    ListExpr *list = (ListExpr *)exp;

    int size = vector_size(list->vec);
    KlrValue *items[size > 0 ? size : 1];

    Expr *e;
    vector_foreach(e, list->vec) {
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        items[i__] = e->ir_val;
    }

    emit_ir_type(ps, exp);
    KlrValue *callee = exp->ir_val;
    ASSERT(callee);

    // a list is mutable: always built afresh, even from constant items
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    exp->ir_val = emit_list_call(ps, &bldr, callee, items, size, exp->ts);
}

/* A constant that may be shared from the const pool: an immutable value. A
 * tuple, range or slice is immutable only if all its items are, whoever
 * built it (emit_ir_tuple, const-copy-prop, ...). */
static int is_immutable_const(KlrValue *v)
{
    if (!klr_is_const(v)) return 0;
    KlrConst *c = (KlrConst *)v;
    switch (c->which) {
        case CONST_NONE:
        case CONST_INT:
        case CONST_UINT:
        case CONST_FLT:
        case CONST_BFLT16:
        case CONST_BOOL:
        case CONST_STR:
            return 1;
        case CONST_TUPLE:
        case CONST_RANGE:
        case CONST_SLICE: {
            KlrValue *item;
            vector_foreach(item, c->list) {
                if (item && !is_immutable_const(item)) return 0;
            }
            return 1;
        }
        default:
            return 0;
    }
}

static void emit_ir_tuple(ParserState *ps, Expr *exp)
{
    TupleExpr *tuple = (TupleExpr *)exp;

    int size = vector_size(tuple->vec);
    KlrValue *items[size];
    int konst = 1;

    Expr *e;
    vector_foreach(e, tuple->vec) {
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        items[i__] = e->ir_val;
        // a const tuple holds only immutable items
        if (!is_immutable_const(e->ir_val)) konst = 0;
    }

    emit_ir_type(ps, exp);

    if (konst) {
        KlrValue *lit = klr_const_tuple(items, size, exp->ts, MOD);
        exp->ir_val = lit;
    } else {
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *ret = klr_build_tuple(&bldr, items, size, exp->ts, "");
        exp->ir_val = ret;
    }
}

/*
 * A map key takes part in compile-time duplicate-key merging only when it is a
 * basic-type constant (int/uint/float/bf16/bool/str) or a read-only compound of
 * them (tuple/range). Lists and maps are excluded because they are mutable:
 * the runtime may compare them by identity, not by content. Object keys are
 * excluded as well: their hash()/__eq__ are user code and must run per entry.
 */
static int is_mergeable_key(KlrValue *key)
{
    if (!klr_is_const(key)) return 0;

    switch (((KlrConst *)key)->which) {
        case CONST_INT:
        case CONST_UINT:
        case CONST_FLT:
        case CONST_BFLT16:
        case CONST_BOOL:
        case CONST_STR:
        case CONST_TUPLE:
        case CONST_RANGE:
            return 1;
        default:
            return 0;
    }
}

/*
 * Deep equality for mergeable map keys, mirroring the runtime _dict_key_eq_():
 * only same-category keys compare equal (bool/int never merge, issue-18);
 * floats compare with `==`, so 0.0 and -0.0 are one key while NaN never equals
 * itself and two NaN keys stay separate. Tuples and ranges are read-only, so
 * comparing their items is enough; an incomparable item makes the whole key
 * unequal, which only disables a merge - it can never merge two keys the
 * runtime considers distinct.
 */
static int mergeable_key_equal(KlrValue *k1, KlrValue *k2)
{
    if (!klr_is_const(k1) || !klr_is_const(k2)) return 0;

    KlrConst *c1 = (KlrConst *)k1;
    KlrConst *c2 = (KlrConst *)k2;

    /* float and bf16 share the runtime is_float() fast path, width ignored */
    if (klr_const_is_float(c1->which) && klr_const_is_float(c2->which)) {
        return c1->fval == c2->fval;
    }

    if (c1->which != c2->which) return 0;

    switch (c1->which) {
        case CONST_INT:
        case CONST_UINT:
            return c1->len == c2->len && c1->ival == c2->ival;
        case CONST_BOOL:
            return c1->bval == c2->bval;
        case CONST_STR:
            /*
             * string constants are interned per module, so the pointer check
             * usually hits and the content compare is only a fallback
             */
            if (c1->sval == c2->sval) return 1;
            return c1->len == c2->len && !memcmp(c1->sval, c2->sval, c1->len);
        case CONST_TUPLE:
        case CONST_RANGE: {
            int len = vector_size(c1->list);
            if (len != vector_size(c2->list)) return 0;
            for (int i = 0; i < len; i++) {
                KlrValue *e1 = vector_get(c1->list, i);
                KlrValue *e2 = vector_get(c2->list, i);
                if (!mergeable_key_equal(e1, e2)) return 0;
            }
            return 1;
        }
        default:
            return 0;
    }
}

/* map literal: {k0: v0, k1: v1, ...} lowers to `new @dict` + `call
 * @dict:__init__` + one `seq.set` per pair, exactly like `dict[K, V]()`
 * followed by N assignments. Keys and values are still evaluated first, in
 * source order, so side effects keep their original order. Duplicate
 * mergeable constant keys are merged before the sets are emitted (issue-19).
 * A map is always built afresh, even when every key and value is a constant:
 * a dict is mutable, so sharing one instance through the const pool would leak
 * mutations between evaluations (and the machine-level constant loader has no
 * dict form). `exp->ts` is already resolved by parse_map(), which also sets
 * `exp->sym` to the dict[K, V] instance, so emit_ir_type() can supply the klass
 * operand that `new` needs.
 * Unlike the former `build_intern @map` form this has no 2N-contiguous-register
 * cap (each set uses only 3 slots and the dict register is reused), and every
 * set propagates an exception raised by a user key's hash(). */
static void emit_ir_map(ParserState *ps, Expr *exp)
{
    MapExpr *map = (MapExpr *)exp;

    int size = vector_size(map->vec);
    KlrValue *keys[size > 0 ? size : 1];
    KlrValue *vals[size > 0 ? size : 1];
    TypeSpec *key_ts = literal_type_arg(exp->ts, 0);
    TypeSpec *val_ts = literal_type_arg(exp->ts, 1);

    Expr *e;
    vector_foreach(e, map->vec) {
        MapEntryExpr *entry = (MapEntryExpr *)e;

        Expr *key = entry->key;
        key->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, key);
        if (!key->ir_val) return;
        keys[i__] = literal_item(ps, key->ir_val, key_ts);

        Expr *val = entry->val;
        val->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, val);
        if (!val->ir_val) return;
        vals[i__] = literal_item(ps, val->ir_val, val_ts);
    }

    /*
     * Merge duplicate constant keys at compile time (issue-19): the first
     * occurrence keeps its position and the last value wins, the same way the
     * runtime dict overwrites an entry. All keys and values were already
     * evaluated above in source order, so dropping a duplicated seq.set never
     * drops a side effect; non-constant keys keep one seq.set each, so a user
     * hash() still runs (and may raise) per entry.
     */
    int out = 0;
    for (int i = 0; i < size; i++) {
        int dup = -1;
        if (is_mergeable_key(keys[i])) {
            for (int j = 0; j < out; j++) {
                if (is_mergeable_key(keys[j]) && mergeable_key_equal(keys[j], keys[i])) {
                    dup = j;
                    break;
                }
            }
        }

        if (dup >= 0) {
            vals[dup] = vals[i];
            continue;
        }

        /* `out` never runs ahead of `i`, so compacting in place is safe */
        keys[out] = keys[i];
        vals[out] = vals[i];
        out++;
    }

    emit_ir_type(ps, exp);
    KlrValue *callee = exp->ir_val;
    ASSERT(callee);

    /* `__init__` is looked up in the class scope: the `__init__` cache is only
     * filled by a `dict(...)` call the parser resolved, which need not exist in
     * this module (a bare `{1: 2}` literal never resolves one). */
    Symbol *kls_sym = get_symbol_by_id(callee->ts->sym_id);
    ASSERT(kls_sym && kls_sym->kind == SYM_CLASS);
    Symbol *init_sym = stbl_get(kls_sym->stbl, "__init__");
    ASSERT(init_sym);
    KlrValue *init_fn = get_callable(ps, init_sym);
    if (klr_is_extfunc(init_fn)) ((KlrExtFunc *)init_fn)->proto = init_sym->ts;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *ret = klr_build_new(&bldr, callee, exp->ts, "");
    SET_IR_LOC(ret, exp);

    /* dict.__init__ takes no argument beyond self. */
    KlrValue *all[1] = { ret };
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_call(&bldr, init_fn, no_type_spec(), all, 1, "");

    for (int i = 0; i < out; i++) {
        klr_builder_end(&bldr, ps->scope->bb);
        klr_build_seq_set(&bldr, ret, keys[i], vals[i]);
    }

    exp->ir_val = ret;
}

static void emit_ir_kw(ParserState *ps, Expr *exp) { UNREACHABLE(); }

static void emit_ir_bang(ParserState *ps, Expr *exp)
{
    BangExpr *bang = (BangExpr *)exp;
    Expr *e = bang->exp;
    e->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;

    TypeSpec *opt_ts = e->ts;
    if (!type_is_optional(opt_ts)) {
        // for shadow variable:
        // warning: bang operator applied on non-nullable variable
        exp->ir_val = e->ir_val;
        return;
    }

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    TypeSpec *src_ts = opt_ts->opt.src;
    KlrValue *v = klr_build_cast(&bldr, e->ir_val, src_ts, "");
    SET_IR_LOC(v, exp);
    exp->ir_val = v;
}

static void emit_ir_const_placeholder(ParserState *ps, Expr *exp)
{
    ConstPlaceholderExpr *cp = (ConstPlaceholderExpr *)exp;
    Literal *lit = cp->lit;
    KlrModule *m = MOD;

    switch (lit->which) {
        case LIT_INT: {
            if (lit->sign) {
                exp->ir_val = klr_const_int(lit->ival, cp->ts, m);
            } else {
                exp->ir_val = klr_const_uint(lit->ival, cp->ts, m);
            }
            break;
        }
        case LIT_FLT:
        case LIT_BFLT16: {
            exp->ir_val = klr_const_float(lit->fval, cp->ts, m);
            break;
        }
        case LIT_BOOL: {
            exp->ir_val = klr_const_bool(lit->bval, m);
            break;
        }
        case LIT_STR: {
            exp->ir_val = klr_const_str(lit->sval, lit->len, m);
            break;
        }
        case LIT_NONE: {
            exp->ir_val = klr_const_none(m);
            break;
        }
        default: {
            UNREACHABLE();
            break;
        }
    }

    SET_IR_LOC(exp->ir_val, exp);
}

/*
 * Ensure the IR container of an `is T` target class exists (local or external),
 * mirroring emit_ir_type. An instance target uses its origin class.
 */
static KlrValue *switch_target_klass_ir(ParserState *ps, Symbol *sym)
{
    if (sym->kind == SYM_INSTANCE) sym = ((InstanceSymbol *)sym)->origin;

    if (!sym->ir_val) {
        KlassSymbol *kls = (KlassSymbol *)sym;
        if (sym->flags & SYM_FLAGS_EXT) {
            Symbol *parent = sym->parent;
            sym->ir_val = klr_add_ext_klass(MOD, parent->name, kls->instance_ts, sym->name);
        } else {
            sym->ir_val = klr_add_klass(MOD, kls->instance_ts, sym->name);
        }
    }
    return sym->ir_val;
}

static KlrValue *emit_is_as_operand(ParserState *ps, Expr *operand)
{
    operand->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, operand);
    return operand->ir_val;
}

static void emit_ir_is(ParserState *ps, Expr *exp)
{
    IsExpr *is = (IsExpr *)exp;
    KlrValue *operand = emit_is_as_operand(ps, is->exp);
    if (!operand) return;

    switch (is->result) {
        case ALWAYS_TRUE: {
            exp->ir_val = klr_const_bool(1, MOD);
            break;
        }

        case ALWAYS_FALSE: {
            exp->ir_val = klr_const_bool(0, MOD);
            break;
        }

        case RUNTIME_CHECK: {
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);

            Symbol *target_sym = is->target_sym;
            KlrValue *target_kls = switch_target_klass_ir(ps, target_sym);
            exp->ir_val = klr_build_is(&bldr, operand, target_kls, is->target_ts, "");
            KlrInsn *insn = (KlrInsn *)exp->ir_val;

            if (target_sym->kind == SYM_INSTANCE) {
                target_sym = ((InstanceSymbol *)target_sym)->origin;
            }
            ASSERT(target_sym && target_sym->path && target_sym->name);
            insn->target_path = atom(target_sym->path);
            insn->target_name = atom(target_sym->name);
            break;
        }

        default: {
            UNREACHABLE();
            break;
        }
    }
}

static void emit_ir_as(ParserState *ps, Expr *exp)
{
    AsExpr *as = (AsExpr *)exp;
    KlrValue *operand = emit_is_as_operand(ps, as->exp);
    if (!operand) return;

    switch (as->result) {
        case ALWAYS_TRUE: {
            ASSERT(as->exp->ts->sym_id == as->target_ts->sym_id);
            exp->ir_val = operand;
            break;
        }

        case ALWAYS_FALSE: {
            exp->ir_val = klr_const_none(MOD);
            break;
        }

        case RUNTIME_CHECK: {
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);

            Symbol *target_sym = as->target_sym;
            KlrValue *target_kls = switch_target_klass_ir(ps, target_sym);
            exp->ir_val = klr_build_as(&bldr, operand, target_kls, as->target_ts, "");
            KlrInsn *insn = (KlrInsn *)exp->ir_val;

            if (target_sym->kind == SYM_INSTANCE) {
                target_sym = ((InstanceSymbol *)target_sym)->origin;
            }
            ASSERT(target_sym && target_sym->path && target_sym->name);
            insn->target_path = atom(target_sym->path);
            insn->target_name = atom(target_sym->name);
            break;
        }

        default: {
            UNREACHABLE();
            break;
        }
    }
}

static void emit_ir_contains(ParserState *ps, Expr *exp)
{
    InExpr *in = (InExpr *)exp;
    Expr *obj = in->rhs;
    Expr *val = in->lhs;

    obj->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, obj);
    if (!obj->ir_val) return;

    val->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, val);
    if (!val->ir_val) return;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    exp->ir_val = klr_build_contains(&bldr, obj->ir_val, val->ir_val, "");
}

/* Adapt a fallback value to the coalesce result type: the same type moves
 * as-is, a compatible distinct type goes through `cast` (the insn behind
 * `as`). Optional values always move: casting them would insert a runtime
 * nil check that could trap on a known-nil shadow value, and casting TO an
 * optional is rejected by klr_build_cast. */
static KlrValue *coalesce_fit(ParserState *ps, KlrValue *val, TypeSpec *res_ts)
{
    if (!val->ts || !res_ts || val->ts == res_ts) return val;
    /* a function/class symbol is already the value itself: no optional wrapper
     * to strip and no runtime conversion, the semantic pass checked the fit */
    if (klr_is_sym_const(val)) return val;
    if (type_spec_equal_exact(val->ts, res_ts)) return val;
    if (type_is_optional(val->ts) || type_is_optional(res_ts)) return val;
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    return klr_build_cast(&bldr, val, res_ts, "");
}

/*
 * Lower `??` to a short-circuiting CFG diamond, mirroring emit_ir_logical.
 * The SSA construction pass inserts the phi for the result local at end_bb
 * (two predecessors, def_count == 2).
 *
 *   entry:  %cond = cmpne %lhs, nil
 *           branch %cond, label %unwrap, label %rhs
 *   unwrap: %u = cast %lhs -> T        (the same unwrap `!` uses)
 *           move %result, %u ; jmp %end
 *   rhs:    <eval rhs>                 (ONLY when lhs is nil: lazy rhs)
 *           move %result, %rhs ; jmp %end
 *   end:    %result
 *
 * Compile-time folds (no diamond):
 *   - non-optional lhs: only a shadow variable known to be nil survives the
 *     semantic pass here, so the result is always rhs and the lhs load is dead;
 *   - bare `nil` lhs (CONST_NONE once loaded): same, the result is rhs;
 *   - bare `nil` rhs: `a ?? nil` is exactly `a`, alias the lhs value.
 *
 * The chained form `T? ?? U?` keeps an optional result: with the same
 * unwrapped type the lhs optional value moves as-is; with distinct types it
 * is unwrapped then cast T -> U (cast rejects optional targets).
 */
static void emit_ir_coalesce(ParserState *ps, Expr *exp)
{
    KlrValue *fn = CURRENT_FUNC;
    CoalesceExpr *co = (CoalesceExpr *)exp;
    Expr *lhs = co->lhs;
    Expr *rhs = co->rhs;

    /* operands may be NULL after the `coalesce_expr COALESCE error` recovery
     * rule; exp->ts is NULL when the semantic pass bailed out. */
    if (!lhs || !rhs || !exp->ts) return;

    TypeSpec *res_ts = exp->ts;

    /* fold: a non-optional lhs can only be a shadow variable known to be nil
     * (every other never-nil lhs is a semantic error), the result is rhs and
     * the dead lhs local is not even loaded. */
    if (!type_is_optional(lhs->ts)) {
        rhs->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, rhs);
        if (!rhs->ir_val) return;
        exp->ir_val = coalesce_fit(ps, rhs->ir_val, res_ts);
        SET_IR_LOC(exp->ir_val, exp);
        return;
    }

    /* 1) evaluate lhs once in the current block (T?) */
    lhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, lhs);
    if (!lhs->ir_val) return;

    /* fold: bare `nil` lhs loads to CONST_NONE, the result is always rhs */
    if (klr_is_const_none(lhs->ir_val)) {
        rhs->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, rhs);
        if (!rhs->ir_val) return;
        exp->ir_val = coalesce_fit(ps, rhs->ir_val, res_ts);
        SET_IR_LOC(exp->ir_val, exp);
        return;
    }

    /* fold: bare `nil` rhs keeps the lhs optional value unchanged, no branch
     * needed (the semantic pass typed the result as lhs->ts exactly here) */
    if (type_is_optional(rhs->ts) && !rhs->ts->opt.src) {
        exp->ir_val = lhs->ir_val;
        SET_IR_LOC(exp->ir_val, exp);
        return;
    }

    KlrBasicBlock *unwrap_bb = klr_append_block(fn, "coalesce-unwrap");
    KlrBasicBlock *rhs_bb = klr_append_block(fn, "coalesce-rhs");
    KlrBasicBlock *end_bb = klr_append_block(fn, "coalesce-end");

    /* 2) result local + nil test; non-nil takes the unwrap path */
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *result = klr_build_local_var(&bldr, res_ts, "coalesce");
    KlrValue *cond = klr_build_cmpne(&bldr, lhs->ir_val, klr_const_none(MOD), "");
    klr_build_jmp_cond(&bldr, cond, unwrap_bb, rhs_bb);

    /* 3) unwrap path: strip the optional the same way `!` does */
    KlrBuilder b1;
    klr_builder_end(&b1, unwrap_bb);
    TypeSpec *lhs_src = lhs->ts->opt.src;
    KlrValue *val = lhs->ir_val;
    if (!type_is_optional(res_ts)) {
        /* `T? ?? T`: the result is the unwrapped value */
        val = klr_build_cast(&b1, val, lhs_src, "");
    } else if (!type_spec_equal_exact(lhs_src, res_ts->opt.src)) {
        /* `T? ?? U?` with distinct unwrapped types: unwrap then convert */
        val = klr_build_cast(&b1, val, lhs_src, "");
        val = klr_build_cast(&b1, val, res_ts->opt.src, "");
    }
    /* else: chained form with the same unwrapped type, the optional lhs
     * value itself is the result (move accepts the type mix). */
    klr_build_move(&b1, result, val);
    klr_build_jmp(&b1, end_bb);

    /* 4) rhs path: evaluated ONLY when lhs is nil (may create/switch blocks,
     * so re-read the current bb before the move) */
    ps->scope->bb = rhs_bb;
    rhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, rhs);
    if (!rhs->ir_val) return;

    KlrValue *fit = coalesce_fit(ps, rhs->ir_val, res_ts);
    KlrBuilder b2;
    klr_builder_end(&b2, ps->scope->bb);
    klr_build_move(&b2, result, fit);
    klr_build_jmp(&b2, end_bb);

    /* 5) join: subsequent IR attaches to end_bb; SSA inserts the phi here */
    ps->scope->bb = end_bb;
    exp->ir_val = result;
    SET_IR_LOC(result, exp);
}

// One branch of an 'if' expression: evaluate it in its block, convert it to the result type
// (class -> trait) and move it into the result local, then jump to the end.
static void emit_ir_if_expr_branch(ParserState *ps, Expr *e, KlrBasicBlock *bb, KlrValue *result,
                                   KlrBasicBlock *end_bb)
{
    ps->scope->bb = bb;
    e->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, e);
    if (!e->ir_val) return;

    // the branch may have created blocks itself ('??', '&&', a nested 'if'), so the move
    // goes to the current block
    KlrValue *val = _build_obj_intf_upcast(ps, e->ir_val, result->ts, "");
    if (!val) val = e->ir_val;
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_move(&bldr, result, val);
    klr_build_jmp(&bldr, end_bb);
}

/*
 * if c { a } else { b } as a value, no new op:
 *
 *   entry: %if = local T            (mutable: two defs, SSA makes the phi at the end)
 *          branch %c, label %then, label %else
 *   then:  <a>; move %if, a; jmp %end
 *   else:  <b>; move %if, b; jmp %end   (else-if: b is the nested 'if' expression)
 *   end:   %if
 */
static void emit_ir_if_expr(ParserState *ps, Expr *exp)
{
    IfExpr *ie = (IfExpr *)exp;
    if (!exp->ts) return;

    KlrValue *fn = CURRENT_FUNC;

    Expr *cond = ie->cond;
    cond->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, cond);
    if (!cond->ir_val) return;

    KlrBasicBlock *then_bb = klr_append_block(fn, "if-expr-then");
    KlrBasicBlock *else_bb = klr_append_block(fn, "if-expr-else");
    KlrBasicBlock *end_bb = klr_append_block(fn, "if-expr-end");

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *result = klr_build_local_var(&bldr, exp->ts, "if");
    klr_build_jmp_cond(&bldr, cond->ir_val, then_bb, else_bb);

    emit_ir_if_expr_branch(ps, ie->then_exp, then_bb, result, end_bb);
    emit_ir_if_expr_branch(ps, ie->else_exp, else_bb, result, end_bb);

    ps->scope->bb = end_bb;
    exp->ir_val = result;
    SET_IR_LOC(result, exp);
}

static void emit_ir_visit_expr(ParserState *ps, Expr *exp)
{
    if (!exp) return;

    /* if errors is greater than MAX_ERRORS, stop parsing */
    if (ps->errors >= MAX_ERRORS) return;

    /* clang-format off */
    static void (*handlers[])(ParserState *, Expr *) = {
        [EXPR_ID_KIND]      = emit_ir_ident,
        [EXPR_LITERAL_KIND] = emit_ir_literal,
        [EXPR_SELF_KIND]    = emit_ir_self,
        [EXPR_LIST_KIND]    = emit_ir_list,
        [EXPR_TUPLE_KIND]   = emit_ir_tuple,
        [EXPR_ANONY_KIND]   = emit_ir_lambda,
        [EXPR_MAP_KIND]     = emit_ir_map,
        [EXPR_TYPE_KIND]    = emit_ir_type,
        [EXPR_CALL_KIND]    = emit_ir_call,
        [EXPR_DOT_KIND]     = emit_ir_dot,
        [EXPR_INDEX_KIND]   = emit_ir_index,
        [EXPR_SLICE_KIND]   = emit_ir_slice,
        [EXPR_UNARY_KIND]   = emit_ir_unary,
        [EXPR_BINARY_KIND]  = emit_ir_binary,
        [EXPR_KW_KIND]      = emit_ir_kw,
        [EXPR_IS_KIND]      = emit_ir_is,
        [EXPR_AS_KIND]      = emit_ir_as,
        [EXPR_IN_KIND]      = emit_ir_contains,
        [EXPR_BANG_KIND]    = emit_ir_bang,
        [EXPR_COALESCE_KIND] = emit_ir_coalesce,
        [EXPR_IF_KIND]      = emit_ir_if_expr,
        [EXPR_CONST_PLACEHOLDER] = emit_ir_const_placeholder,
    };
    /* clang-format on */

    /* every expression kind must be handled; a missing entry means an
     * unimplemented lowering, fail loudly instead of calling a NULL handler */
    void (*handler)(ParserState *, Expr *) = handlers[exp->kind];
    if (!handler) {
        panic("irgen: unsupported expression kind %d", exp->kind);
    }
    handler(ps, exp);
}

static void emit_ir_import(ParserState *ps, Stmt *stmt) {}
static void emit_ir_link(ParserState *ps, Stmt *stmt) {}

static void emit_ir_var_decl(ParserState *ps, Stmt *stmt)
{
    VarDeclStmt *var = (VarDeclStmt *)stmt;
    Expr *exp = var->exp;

    if (exp) {
        exp->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, exp);
        if (!exp->ir_val) return;
    }

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    VarSymbol *sym = (VarSymbol *)var->sym;
    if (sym->scope == VAR_SCOPE_GLOBAL) {
        if (exp) {
            // a class value stored in a trait-typed global is made an interface value
            KlrValue *_val = _build_obj_intf_upcast(ps, exp->ir_val, sym->ts, "");
            if (!_val) _val = exp->ir_val;
            klr_builder_end(&bldr, ps->scope->bb);
            klr_build_set_global(&bldr, sym->ir_val, _val);
        }
    } else if (sym->scope == VAR_SCOPE_LOCAL) {
        if (sym->flags & SYM_FLAGS_MUTABLE) {
            sym->ir_val = klr_build_local_var(&bldr, sym->ts, var->id.name);
        } else {
            sym->ir_val = klr_build_local(&bldr, sym->ts, var->id.name);
        }

        if (exp) {
            KlrValue *_val = _build_obj_intf_upcast(ps, exp->ir_val, sym->ts, "");
            if (!_val) _val = exp->ir_val;
            klr_builder_end(&bldr, ps->scope->bb);
            klr_build_move(&bldr, sym->ir_val, _val);
        }
    } else if (sym->scope == VAR_SCOPE_FIELD) {
        NYI();
    } else {
        UNREACHABLE();
    }
}

static void emit_ir_stmt(ParserState *ps, Stmt *stmt);

static void emit_ir_fields(ParserState *ps, ParserScope *scope, Vector *fields)
{
    KlrBuilder bldr;

    VarDeclStmt *s;
    vector_foreach(s, fields) {
        ASSERT(s->kind == STMT_VAR_KIND);
        VarSymbol *var_sym = (VarSymbol *)s->sym;
        ASSERT(var_sym->scope == VAR_SCOPE_FIELD);
        Expr *e = s->exp;
        if (e) {
            emit_ir_visit_expr(ps, e);
            ASSERT(e->ir_val);
            ASSERT(var_sym->ir_val);
            KlrValue *self = METHOD_SELF;
            ASSERT(self);
            KlrValue *_val = _build_obj_intf_upcast(ps, e->ir_val, var_sym->ts, "");
            if (!_val) _val = e->ir_val;
            klr_builder_end(&bldr, scope->bb);
            KlrValue *store = klr_build_set_field(&bldr, self, var_sym->ir_val, _val);

            // the field-default line is a debugger stop point (-g only, issue-174)
            klr_set_dbginfo(ps, store, s->loc);
        }
    }
}

static void build_return(ParserState *ps, KlrValue *exp_val, Loc loc)
{
    FuncSymbol *fn_sym = get_current_function(ps);
    TypeSpec *ret_ts = klr_lower_type(fn_sym->ret);

    KlrValue *ret_ir_val = _build_obj_intf_upcast(ps, exp_val, ret_ts, "");

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    if (!ret_ir_val) {
        KlrValue *cast = exp_val;
        ret_ir_val = cast;
        if (cast->kind != KLR_VALUE_FUNC && cast->kind != KLR_VALUE_EXT_FUNC &&
            cast->kind != KLR_VALUE_KLASS && cast->kind != KLR_VALUE_EXT_KLASS &&
            cast->ts != ret_ts && !type_is_any_or_opt_any(ret_ts) &&
            !(type_is_proto(cast->ts) && type_is_proto(ret_ts) &&
              type_spec_equal_exact(cast->ts, ret_ts))) {
            if (!type_is_optional(ret_ts)) {
                log_info("implicit cast from");
                log_type_spec(cast->ts);
                log_info("  to");
                log_type_spec(ret_ts);
                ret_ir_val = klr_build_cast(&bldr, cast, ret_ts, "");
            }
        }
    }

    KlrValue *ret_insn = klr_build_ret(&bldr, ret_ir_val);

    // the return line is a debugger stop point, emitted only under -g; without
    // it the lineinfo keeps the source-expression density used by tracebacks
    klr_set_dbginfo(ps, ret_insn, loc);
}

/* A call of std/builtin's panic() or unreachable(): it never returns. */
static int is_noreturn_insn(KlrInsn *insn)
{
    if (insn->code == OP_UNREACHABLE) return 1;
    if (insn->code != OP_CALL && insn->code != OP_IR_CALL) return 0;

    // a call through a value, as a trait method or a function variable, has no name
    KlrValue *callee = insn_oper_value(insn, 0);
    if (!callee || !callee->name) return 0;
    if (!str_equal(callee->name, "panic") && !str_equal(callee->name, "unreachable")) return 0;

    if (callee->kind == KLR_VALUE_EXT_FUNC) {
        KlrExtFunc *f = (KlrExtFunc *)callee;
        return !f->klass && str_equal(f->module->name, "std/builtin");
    }
    // the calls inside std/builtin itself
    return callee->kind == KLR_VALUE_FUNC && !((KlrFunc *)callee)->klass;
}

/* Whether `bb` calls panic() or unreachable(): its path ends there. */
static int block_never_ends(KlrBasicBlock *bb)
{
    KlrInsn *insn;
    insn_foreach(insn, bb) {
        if (is_noreturn_insn(insn)) return 1;
    }
    return 0;
}

/*
 * Whether `target` can be reached from the entry of `fn`. A branch on a constant follows its taken
 * edge only, so the end of `while true { ... }` is reached only through a `break`; a block that
 * calls panic() or unreachable() goes nowhere.
 */
static int block_is_reachable(KlrFunc *fn, KlrBasicBlock *target)
{
    Vector seen = VECTOR_INIT_PTR;
    Vector todo = VECTOR_INIT_PTR;
    vector_push_back(&todo, &fn->sbb);

    int found = 0;
    while (!vector_empty(&todo)) {
        KlrBasicBlock *bb;
        vector_pop_back(&todo, &bb);

        int visited = 0;
        KlrBasicBlock *old;
        vector_foreach(old, &seen) {
            if (old == bb) visited = 1;
        }
        if (visited) continue;
        vector_push_back(&seen, &bb);

        if (bb == target) {
            found = 1;
            break;
        }
        if (block_never_ends(bb)) continue;

        KlrInsn *last = insn_last(bb);
        if (last && last->code == OP_IR_JMP_COND) {
            // the condition, then the reserved fused operand, then the two targets
            KlrValue *cond = insn_oper_value(last, 0);
            if (klr_is_const(cond) && ((KlrConst *)cond)->which == CONST_BOOL) {
                int taken = ((KlrConst *)cond)->ival ? 2 : 3;
                KlrBasicBlock *next = (KlrBasicBlock *)insn_oper_value(last, taken);
                vector_push_back(&todo, &next);
                continue;
            }
        }

        KlrEdge *edge;
        edge_out_foreach(edge, bb) {
            vector_push_back(&todo, &edge->dst);
        }
    }

    vector_fini(&seen);
    vector_fini(&todo);
    return found;
}

static void emit_ir_func_decl(ParserState *ps, Stmt *stmt)
{
    FuncDeclStmt *fn = (FuncDeclStmt *)stmt;
    Symbol *sym = fn->sym;
    ParserScope *scope = enter_scope(ps, SCOPE_FUNC, 0, fn->id.name);
    KlrBasicBlock *entry = klr_append_block(sym->ir_val, "entry");
    scope->bb = entry;
    scope->sym = sym;

    if (str_equal(sym->name, "__init__")) {
        emit_ir_fields(ps, scope, fn->data);
    }

    int need_emit_body = 1;
    if (fn->is_expr_body) {
        // `= expr`: the value is returned
        Stmt *s = vector_at(fn->body, 0);
        emit_ir_stmt(ps, s);
        Expr *exp = ((ExprStmt *)s)->exp;
        if (exp && !type_is_no_type(exp->ts) && exp->ir_val) {
            build_return(ps, exp->ir_val, exp->loc);
        }
        need_emit_body = 0;
    }

    if (need_emit_body) {
        Stmt *s;
        vector_foreach(s, fn->body) {
            if (!s) continue;
            emit_ir_stmt(ps, s);
        }
    }

    KlrBasicBlock *last = scope->bb;
    Annotation *ann = &fn->flags.ann;

    if (ann->ident && str_equal(ann->ident, "noline")) {
        // keep the call real so a runtime @mock stub can replace it
        ((KlrFunc *)sym->ir_val)->no_inline = 1;
    }

    /* '@specialized' + '@native' normalizes the native marker into ann2, so
       check both annotation slots (mirrors is_native_func() in parser.c). */
    Annotation *ann2 = &fn->flags.ann2;
    int is_native = (ann->ident && !strcmp(ann->ident, "native")) ||
                    (ann2->ident && !strcmp(ann2->ident, "native"));
    if (ann && ann->ident &&
        (!strcmp(ann->ident, "intrinsic") || (is_native && vector_empty(fn->body)))) {
        // no koala body: it must be called, never inlined
        ((KlrFunc *)sym->ir_val)->no_inline = 1;
        KlrBuilder bldr;
        klr_builder_end(&bldr, last);
        KlrValue *op = klr_build_unreachable(&bldr);
        klr_set_loc(op, ps->filename, fn->id.loc);
    } else {
        if (!block_has_terminator(last) && !type_is_no_type(((FuncSymbol *)sym)->ret) &&
            block_is_reachable((KlrFunc *)sym->ir_val, last) && !block_never_ends(last)) {
            BUF(buf);
            type_spec_print(((FuncSymbol *)sym)->ret, &buf);
            kl_error(fn->id.loc, "missing return in function '%s', which returns '%s'.",
                     fn->id.name, BUF_STR(buf));
            FINI_BUF(buf);
        }
        klr_add_last_return(last);
    }

    if (dump_no_opt_ir_enabled()) {
        fprintf(stdout, "--- IR Dump After ir-gen(no-opt) ---\n");
        klr_print_func((KlrFunc *)sym->ir_val, stdout);
    }

    exit_scope(ps);
}

static void emit_ir_class(ParserState *ps, Stmt *stmt)
{
    KlassDeclStmt *kls = (KlassDeclStmt *)stmt;
    Symbol *sym = kls->sym;

    ScopeKind scope_kind = (kls->kind == STMT_CLASS_KIND) ? SCOPE_CLASS : SCOPE_TRAIT;
    ParserScope *scope = enter_scope(ps, scope_kind, 0, sym->name);
    scope->sym = sym;

    Vector fields = VECTOR_INIT_PTR;

    Stmt *s;
    vector_foreach(s, kls->stmts) {
        if (!s) continue;
        if (s->kind == STMT_VAR_KIND) {
            vector_push_back(&fields, &s);
            continue;
        }
    }

    vector_foreach(s, kls->stmts) {
        if (!s || s->kind != STMT_FUNC_KIND) continue;
        FuncDeclStmt *method = (FuncDeclStmt *)s;
        Symbol *sym = method->sym;

        if (sym->flags & SYM_FLAGS_STATIC) continue;

        if (str_equal(sym->name, "__init__")) {
            method->data = &fields;
        }
        emit_ir_stmt(ps, s);
    }

    vector_fini(&fields);

    exit_scope(ps);
}

static void emit_ir_trait(ParserState *ps, Stmt *stmt) {}

// call '__exit__' of the resource of a 'with' scope
static void build_with_exit(ParserState *ps, ParserScope *with_sc)
{
    ASSERT(with_sc->block_type == WITH_BLOCK);
    ASSERT(with_sc->with_res && with_sc->with_exit);
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *args[1] = { with_sc->with_res };
    KlrValue *callable = get_callable(ps, with_sc->with_exit);
    klr_build_call(&bldr, callable, no_type_spec(), args, 1, "");
}

// before leaving the scopes up to 'stop' (exclusive, NULL for the function),
// call '__exit__' of every 'with' scope in between, innermost first
static void build_with_exits(ParserState *ps, ParserScope *stop)
{
    ParserScope *sc = ps->scope;
    while (sc && sc != stop && sc->kind == SCOPE_BLOCK) {
        if (sc->block_type == WITH_BLOCK) build_with_exit(ps, sc);
        sc = sc->next;
    }
}

static int has_with_scope(ParserState *ps, ParserScope *stop)
{
    ParserScope *sc = ps->scope;
    while (sc && sc != stop && sc->kind == SCOPE_BLOCK) {
        if (sc->block_type == WITH_BLOCK) return 1;
        sc = sc->next;
    }
    return 0;
}

static void emit_ir_return(ParserState *ps, Stmt *stmt)
{
    RetStmt *ret = (RetStmt *)stmt;
    Expr *exp = ret->exp;
    if (!exp) {
        build_with_exits(ps, NULL);
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *ret_insn = klr_build_ret_void(&bldr);
        klr_set_dbginfo(ps, ret_insn, stmt->loc);
        return;
    }

    exp->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, exp);
    if (!exp->ir_val) return;

    // the value is computed before '__exit__' is called
    if (has_with_scope(ps, NULL)) {
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *tmp = klr_build_local(&bldr, exp->ts, "with.ret");
        klr_build_move(&bldr, tmp, exp->ir_val);
        build_with_exits(ps, NULL);
        build_return(ps, tmp, stmt->loc);
        return;
    }

    build_return(ps, exp->ir_val, stmt->loc);

    // add a dead block after return to avoid generating code after return
    // ps->scope->bb = klr_append_block(CURRENT_FUNC, "dead.code");

    // The front-end will guarantee that there is no code after return
    // statement, so we don't need to append a new block here, just set current
    // block to NULL to avoid generating ir for unreachable code If the
    // front-end allows code after return statement in the future, we can
    // uncomment the above line to append a new block for unreachable code
    // ps->scope->bb = NULL;
}

static void emit_ir_expr(ParserState *ps, Stmt *stmt)
{
    ExprStmt *s = (ExprStmt *)stmt;
    Expr *exp = s->exp;
    exp->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, exp);
}

static void emit_ir_visit_block(ParserState *ps, Vector *block)
{
    Stmt *s;
    vector_foreach(s, block) {
        if (!s) continue;
        emit_ir_stmt(ps, s);
    }
}

static void emit_ir_if_let_stmt(ParserState *ps, Stmt *stmt);

static void emit_ir_if_stmt(ParserState *ps, Stmt *stmt)
{
    KlrValue *fn = CURRENT_FUNC;

    IfStmt *s = (IfStmt *)stmt;
    Expr *cond = s->cond;

    cond->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, cond);
    if (!cond->ir_val) return;

    KlrBasicBlock *if_then = klr_append_block(fn, "if-then");
    KlrBasicBlock *if_else = klr_append_block(fn, "if-else");
    KlrBasicBlock *if_end = klr_append_block(fn, "if-end");

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp_cond(&bldr, cond->ir_val, if_then, if_else);

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, IF_BLOCK, "if-block");
    sc->bb = if_then;
    emit_ir_visit_block(ps, s->block);

    if (!block_has_terminator(sc->bb)) {
        KlrBuilder _bldr;
        klr_builder_end(&_bldr, sc->bb);
        klr_build_jmp(&_bldr, if_end);
    }

    exit_scope(ps);

    if (s->_else) {
        ParserScope *_sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "else-block");
        _sc->bb = if_else;

        if (s->_else->kind == STMT_BLOCK_KIND) {
            emit_ir_visit_block(ps, ((BlockStmt *)s->_else)->stmts);
        } else if (s->_else->kind == STMT_IF_KIND) {
            emit_ir_if_stmt(ps, s->_else);
        } else {
            emit_ir_if_let_stmt(ps, s->_else);
        }

        if (!block_has_terminator(_sc->bb)) {
            KlrBuilder _bldr;
            klr_builder_end(&_bldr, _sc->bb);
            klr_build_jmp(&_bldr, if_end);
        }

        exit_scope(ps);
    } else {
        KlrBuilder _bldr;
        klr_builder_end(&_bldr, if_else);
        klr_build_jmp(&_bldr, if_end);
    }

    ps->scope->bb = if_end;
}

static void build_while_cond(ParserState *ps, Expr *cond, KlrBasicBlock *body, KlrBasicBlock *end)
{
    KlrValue *cond_val = NULL;
    if (cond != NULL) {
        cond->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, cond);
        if (!cond->ir_val) return;
        cond_val = cond->ir_val;
    } else {
        // while true
        cond_val = klr_const_bool(1, MOD);
    }

    KlrBasicBlock *bb = ps->scope->bb;
    KlrBuilder cond_bldr;
    klr_builder_end(&cond_bldr, bb);
    klr_build_jmp_cond(&cond_bldr, cond_val, body, end);
}

/*
cond:
    jmp_if %cond, body, end
body:
    jmp_if %cond, body, end
end:
*/
static void emit_ir_while_stmt(ParserState *ps, Stmt *stmt)
{
    KlrValue *fn = CURRENT_FUNC;

    WhileStmt *s = (WhileStmt *)stmt;
    Expr *cond = s->cond;

    KlrBasicBlock *while_cond = klr_append_block(fn, "while-cond");
    KlrBasicBlock *while_body = klr_append_block(fn, "while-body");
    KlrBasicBlock *while_end = klr_append_block(fn, "while-end");

    // current block jmp to cond block
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp(&bldr, while_cond);

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "while-cond");
    sc->bb = while_cond;

    build_while_cond(ps, cond, while_body, while_end);

    exit_scope(ps);

    sc = enter_scope(ps, SCOPE_BLOCK, WHILE_BLOCK, "while-block");
    sc->bb = while_body;

    // save continue_bb and break_bb for `break` and `continue`
    sc->continue_bb = while_cond;
    sc->break_bb = while_end;

    emit_ir_visit_block(ps, s->block);

    // add jmp to cond block
    if (!block_has_terminator(sc->bb)) {
        build_while_cond(ps, cond, while_body, while_end);
    }

    exit_scope(ps);

    ps->scope->bb = while_end;
}

/* `subject <op> pattern` for a value case. Like emit_ir_binary, integer/float operands of
 * different widths are widened to a common type before the compare; an enum subject compares
 * against its int64 member value directly (the enum is gone in the IR). */
static KlrValue *switch_cmp(KlrBuilder *bldr, KlrValue *subj, KlrValue *patval, OpCode op)
{
    TypeSpec *a = subj->ts;
    TypeSpec *b = patval->ts;
    KlrValue *lv = subj;
    KlrValue *rv = patval;

    if (a != b && !type_is_enum(a)) {
        TypeSpec *common = NULL;
        if (type_is_int(a) && type_is_int(b)) {
            common = int64_type_spec();
        } else if (type_is_uint(a) && type_is_uint(b)) {
            common = uint64_type_spec();
        } else if (type_is_float(a) && type_is_float(b)) {
            common = float64_type_spec();
        }
        if (common) {
            if (lv->ts != common) lv = klr_build_cast(bldr, lv, common, "");
            if (rv->ts != common) rv = klr_build_cast(bldr, rv, common, "");
        }
    }

    return klr_build_cmp(bldr, lv, rv, op, "");
}

static KlrValue *build_switch_eq(KlrBuilder *bldr, KlrValue *subj, KlrValue *patval)
{
    return switch_cmp(bldr, subj, patval, OP_BINARY_EQ);
}

/* Build the bool test of one case pattern against the already-evaluated subject value. The
 * pattern's own expression (container / compared value) is emitted into the current block. */
static KlrValue *build_switch_pattern_test(ParserState *ps, KlrValue *subj, CasePattern *pat)
{
    if (pat->kind == CASE_PAT_IS) {
        if (pat->result == ALWAYS_TRUE) return klr_const_bool(1, MOD);
        if (pat->result == ALWAYS_FALSE) return klr_const_bool(0, MOD);

        KlrValue *kls = switch_target_klass_ir(ps, pat->target_sym);
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *v = klr_build_is(&bldr, subj, kls, pat->target_ts, "");

        Symbol *tsym = pat->target_sym;
        if (tsym->kind == SYM_INSTANCE) tsym = ((InstanceSymbol *)tsym)->origin;
        KlrInsn *insn = (KlrInsn *)v;
        insn->target_path = atom(tsym->path);
        insn->target_name = atom(tsym->name);
        return v;
    }

    if (pat->kind == CASE_PAT_IN) {
        Expr *container = pat->exp;
        container->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, container);
        if (!container->ir_val) return NULL;
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        return klr_build_contains(&bldr, container->ir_val, subj, "");
    }

    /* CASE_PAT_VALUE */
    Expr *pe = pat->exp;
    pe->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, pe);
    if (!pe->ir_val) return NULL;
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    return build_switch_eq(&bldr, subj, pe->ir_val);
}

/* Where a clause's tests go when none matches: the next clause's test block, the default
 * clause's body, or the switch end. */
static KlrBasicBlock *switch_fallthrough(SwitchStmt *s, int i, int n, KlrBasicBlock **body_bb,
                                         KlrBasicBlock **test_bb, KlrBasicBlock *end_bb)
{
    if (i + 1 < n) {
        CaseClause *nc = vector_get(s->clauses, i + 1);
        if (nc && nc->is_default) return body_bb[i + 1];
        return test_bb[i + 1];
    }
    return end_bb;
}

/* Phase 2a: switches whose subject is an integer or enum and whose case labels are all
 * compile-time constants are dispatched with a balanced binary-search tree instead of a
 * linear compare chain (O(log n) vs O(n)). Other subjects/patterns keep the chain below. */
#define SWITCH_BINARY_MIN_KEYS 4

typedef struct _SwitchBinKey {
    int64_t key;       /* sort key: the constant case value */
    KlrValue *operand; /* the typed pattern value compared against the subject */
    int clause;        /* index of the clause whose body a match enters */
} SwitchBinKey;

static int switch_bin_key_cmp(const void *pa, const void *pb)
{
    const SwitchBinKey *a = pa;
    const SwitchBinKey *b = pb;
    return (a->key > b->key) - (a->key < b->key);
}

/* Emit a lower-bound binary-search tree over sorted keys[lo..hi] into block 'bb'. Each
 * internal node navigates with one 'subject < keys[mid]' compare; a leaf verifies equality.
 * A match enters the clause body; no match falls through to 'fall_bb' (the default body, or
 * the switch end / unreachable block). Worst case ceil(log2(m))+1 compares. */
static void switch_build_bst(ParserState *ps, KlrValue *subj, KlrBasicBlock *bb, SwitchBinKey *keys,
                             int lo, int hi, KlrBasicBlock **body_bb, KlrBasicBlock *fall_bb)
{
    KlrValue *fn = CURRENT_FUNC;
    KlrBuilder b;
    klr_builder_end(&b, bb);

    if (lo > hi) {
        klr_build_jmp(&b, fall_bb);
        return;
    }
    if (lo == hi) {
        KlrValue *eq = switch_cmp(&b, subj, keys[lo].operand, OP_BINARY_EQ);
        klr_build_jmp_cond(&b, eq, body_bb[keys[lo].clause], fall_bb);
        return;
    }

    /* upper mid so the '>= keys[mid]' right half stays balanced */
    int mid = (lo + hi + 1) / 2;
    KlrValue *lt = switch_cmp(&b, subj, keys[mid].operand, OP_BINARY_LT);
    KlrBasicBlock *left = klr_append_block(fn, "switch-lt");
    KlrBasicBlock *right = klr_append_block(fn, "switch-ge");
    klr_build_jmp_cond(&b, lt, left, right);
    switch_build_bst(ps, subj, left, keys, lo, mid - 1, body_bb, fall_bb);
    switch_build_bst(ps, subj, right, keys, mid, hi, body_bb, fall_bb);
}

/* Try to emit a binary-search dispatch. Returns 1 when eligible and built; 0 leaves the IR
 * untouched so the caller falls back to the linear compare chain. Eligible: subject is
 * int/uint/enum, every non-default clause has only constant value patterns, and there are at
 * least SWITCH_BINARY_MIN_KEYS keys (below that the chain is as cheap). 'fall_bb' is where a
 * non-matching subject goes: the default clause body, or the switch end / unreachable block. */
static int switch_emit_binary(ParserState *ps, SwitchStmt *s, KlrValue *subj, KlrBasicBlock *entry,
                              KlrBasicBlock **body_bb, KlrBasicBlock *fall_bb, int n)
{
    TypeSpec *st = subj->ts;
    if (!(type_is_int(st) || type_is_uint(st) || type_is_enum(st))) return 0;

    /* eligibility + key count (no IR emitted, so a fallback stays clean) */
    int m = 0;
    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        if (!clause || clause->is_default) continue;
        int np = vector_size(clause->patterns);
        for (int j = 0; j < np; j++) {
            CasePattern *pat = vector_get(clause->patterns, j);
            if (!pat || pat->kind != CASE_PAT_VALUE || !pat->has_const) return 0;
            m++;
        }
    }
    if (m < SWITCH_BINARY_MIN_KEYS) return 0;

    /* Widen the subject once to the common compare type. An enum stays native: its member
     * values are int64 and the backend compares them with the generic numeric ops. */
    TypeSpec *widen = NULL;
    if (type_is_int(st))
        widen = int64_type_spec();
    else if (type_is_uint(st))
        widen = uint64_type_spec();
    KlrValue *subj_n = subj;
    if (widen && subj->ts != widen) {
        KlrBuilder b;
        klr_builder_end(&b, entry);
        subj_n = klr_build_cast(&b, subj, widen, "");
    }

    /* gather the typed key operands (constant labels emit into the entry block) */
    SwitchBinKey *keys = mm_alloc_fast(m * sizeof(*keys));
    int k = 0;
    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        if (!clause || clause->is_default) continue;
        int np = vector_size(clause->patterns);
        for (int j = 0; j < np; j++) {
            CasePattern *pat = vector_get(clause->patterns, j);
            Expr *pe = pat->exp;
            pe->ctx = EXPR_CTX_LOAD;
            ps->scope->bb = entry;
            emit_ir_visit_expr(ps, pe);
            KlrValue *operand = pe->ir_val;
            ASSERT(operand);
            if (widen && operand->ts != widen) {
                KlrBuilder b;
                klr_builder_end(&b, entry);
                operand = klr_build_cast(&b, operand, widen, "");
            }
            keys[k].key = pat->const_val;
            keys[k].operand = operand;
            keys[k].clause = i;
            k++;
        }
    }
    ps->scope->bb = entry;

    qsort(keys, m, sizeof(*keys), switch_bin_key_cmp);
    switch_build_bst(ps, subj_n, entry, keys, 0, m - 1, body_bb, fall_bb);
    mm_free(keys);
    return 1;
}

/* The linear compare-chain fallback: one test block per clause, multi-pattern clauses chain
 * their tests, and a non-matching subject falls through to the next clause / default / end. */
static void switch_emit_chain(ParserState *ps, SwitchStmt *s, KlrValue *subj, KlrBasicBlock *entry,
                              KlrBasicBlock **body_bb, KlrBasicBlock *nomatch_bb, int n)
{
    KlrValue *fn = CURRENT_FUNC;
    KlrBasicBlock **test_bb = mm_alloc_fast(n * sizeof(*test_bb));
    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        test_bb[i] = NULL;
        if (clause && !clause->is_default) {
            test_bb[i] = (i == 0) ? entry : klr_append_block(fn, "switch-test");
        }
    }

    /* a leading default (the only clause) is entered directly */
    CaseClause *c0 = vector_get(s->clauses, 0);
    if (c0 && c0->is_default) {
        KlrBuilder b;
        klr_builder_end(&b, entry);
        klr_build_jmp(&b, body_bb[0]);
    }

    /* the test chain */
    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        if (!clause || clause->is_default) continue;

        KlrBasicBlock *cur = test_bb[i];
        int np = vector_size(clause->patterns);
        for (int j = 0; j < np; j++) {
            CasePattern *pat = vector_get(clause->patterns, j);
            if (!pat) continue;

            ps->scope->bb = cur;
            KlrValue *test = build_switch_pattern_test(ps, subj, pat);
            /* emitting the pattern expression may have moved the current block */
            cur = ps->scope->bb;
            if (!test) continue;

            KlrBuilder b;
            klr_builder_end(&b, cur);
            if (j == np - 1) {
                KlrBasicBlock *next = switch_fallthrough(s, i, n, body_bb, test_bb, nomatch_bb);
                klr_build_jmp_cond(&b, test, body_bb[i], next);
            } else {
                KlrBasicBlock *cont = klr_append_block(fn, "switch-test");
                klr_build_jmp_cond(&b, test, body_bb[i], cont);
                cur = cont;
            }
        }

        /* a clause whose patterns all failed to emit still needs an exit edge */
        if (!block_has_terminator(cur)) {
            KlrBuilder b;
            klr_builder_end(&b, cur);
            klr_build_jmp(&b, switch_fallthrough(s, i, n, body_bb, test_bb, nomatch_bb));
        }
    }
    mm_free(test_bb);
}

/*
 * Lower a switch to a binary-search tree (integer/enum constant labels, see above) or, for
 * everything else, a chain of conditional branches:
 *
 *   entry:  <subject>; test clause 0 ...
 *   test_i: jmp_if <match>, body_i, test_{i+1}   (a multi-pattern clause chains its tests)
 *   body_i: <case body>; jmp end                 (unless it already terminates)
 *   end:
 *
 * The subject is evaluated once in the entry block and reused by every test. 'case _' has no
 * test: the previous clause falls through to its body.
 */
static void emit_ir_switch(ParserState *ps, Stmt *stmt)
{
    SwitchStmt *s = (SwitchStmt *)stmt;
    Expr *subject = s->exp;

    subject->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, subject);
    if (!subject->ir_val) return;
    KlrValue *subj = subject->ir_val;

    KlrValue *fn = CURRENT_FUNC;
    int n = vector_size(s->clauses);
    if (n == 0) return;

    KlrBasicBlock *entry = ps->scope->bb;
    KlrBasicBlock **body_bb = mm_alloc_fast(n * sizeof(*body_bb));
    for (int i = 0; i < n; i++) {
        body_bb[i] = klr_append_block(fn, "switch-case");
    }
    KlrBasicBlock *end_bb = klr_append_block(fn, "switch-end");

    /* When the switch is exhaustive but has no default, the "no match" path is impossible:
     * end it in 'unreachable' so the join block stays unreachable when every body returns
     * (otherwise the IR would report a missing return). */
    CaseClause *last_clause = vector_get(s->clauses, n - 1);
    int has_default = last_clause && last_clause->is_default;
    KlrBasicBlock *nomatch_bb = end_bb;
    if (s->is_exhaustive && !has_default) {
        nomatch_bb = klr_append_block(fn, "switch-unreachable");
        KlrBuilder b;
        klr_builder_end(&b, nomatch_bb);
        klr_build_unreachable(&b);
    }

    /* Integer/enum constant switches dispatch via a binary-search tree; a non-matching subject
     * goes to the default body when present, else the end / unreachable block. Everything else
     * falls back to the linear compare chain. */
    KlrBasicBlock *fall_bb = has_default ? body_bb[n - 1] : nomatch_bb;
    if (!switch_emit_binary(ps, s, subj, entry, body_bb, fall_bb, n)) {
        switch_emit_chain(ps, s, subj, entry, body_bb, nomatch_bb, n);
    }

    /* the clause bodies */
    for (int i = 0; i < n; i++) {
        CaseClause *clause = vector_get(s->clauses, i);
        if (!clause) continue;
        ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, CASE_BLOCK, "case-block");
        sc->bb = body_bb[i];
        emit_ir_visit_block(ps, clause->block);
        if (!block_has_terminator(sc->bb)) {
            KlrBuilder b;
            klr_builder_end(&b, sc->bb);
            klr_build_jmp(&b, end_bb);
        }
        exit_scope(ps);
    }

    ps->scope->bb = end_bb;
    mm_free(body_bb);
}

struct RangeInfo {
    KlrValue *start;
    KlrValue *end;
    KlrValue *step;
};

static void get_range_info(KlrValue *val, KlrBuilder *bldr, ParserState *ps, struct RangeInfo *out)
{
    ASSERT(type_is_range(val->ts));
    out->start = build_get_field(val->ts, "start", bldr, val, NULL, ps);
    out->end = build_get_field(val->ts, "end", bldr, val, NULL, ps);
    out->step = build_get_field(val->ts, "step", bldr, val, NULL, ps);
}

/*
 * `range(a, b, s)` lowers to `new @range` + `call @range:__init__`. A `for` loop
 * only needs the three bounds, so when the fresh object is used by nothing but
 * that call the whole construction is folded away: the bounds are taken from
 * the call's arguments and both insns are erased.
 */
static int is_new_range(KlrInsn *insn, struct RangeInfo *out, ParserState *ps)
{
    if (insn->code != OP_NEW) return 0;
    if (!type_is_range(insn->ts)) return 0;
    if (insn->use_count != 1) return 0;

    KlrInsn *call = use_first(insn)->insn;
    if (call->code != OP_IR_CALL) return 0;
    /* callee + `__init__(obj, start, end, step)`, and obj must be this very `new` */
    if (call->num_opers != 5) return 0;
    if (insn_oper_value(call, 1) != (KlrValue *)insn) return 0;
    if (!str_equal(insn_oper_value(call, 0)->name, "__init__")) return 0;

    out->start = insn_oper_value(call, 2);
    out->end = insn_oper_value(call, 3);
    out->step = insn_oper_value(call, 4);

    // drop the call first: the `new` still has it as a use
    klr_erase_insn(call);
    return 1;
}

static Symbol *get_iter_func(KlrValue *val, char *name, ParserState *ps)
{
    Symbol *owner = get_symbol_by_id(val->ts->sym_id);
    ASSERT(owner);
    /* an instance gets its methods on demand: the parser resolved this one on
       the instance the type named then, which may be another one now */
    Symbol *method = owner->kind == SYM_INSTANCE
                         ? get_instance_method((InstanceSymbol *)owner, name, ps)
                         : stbl_get(owner->stbl, name);
    if (method) {
        // SYM_INHERITED: the receiver is a trait that inherits the method (e.g. a trait
        // extending Iterable). Keep it: get_callable() takes the slot from the receiver.
        ASSERT(method->kind == SYM_FUNC || method->kind == SYM_INHERITED);
        return method;
    }

    UNREACHABLE();
}

static FuncSymbol *iter_func_decl(Symbol *method)
{
    if (method->kind == SYM_INHERITED) return ((InheritedFunc *)method)->origin;
    ASSERT(method->kind == SYM_FUNC);
    return (FuncSymbol *)method;
}

static KlrValue *build_iter_call(KlrBuilder *bldr, Symbol *method, KlrValue *obj, ParserState *ps)
{
    FuncSymbol *fn = iter_func_decl(method);

    int nargs = vector_size(fn->params) + 1;
    KlrValue *args[nargs];
    args[0] = obj;

    ArgInfo *arg;
    vector_foreach(arg, fn->params) {
        ASSERT(arg->has_dfl_val && arg->dfl_val);
        args[i__ + 1] = _add_literal(ps, arg->dfl_val);
    }

    KlrValue *callable = get_callable(ps, method);
    return klr_build_call(bldr, callable, fn->ret, args, nargs, "");
}

struct SeqInfo {
    KlrValue *seq;
    KlrValue *index;
    KlrValue *len;
};

static void get_seq_info(KlrValue *val, KlrBuilder *bldr, ParserState *ps, struct SeqInfo *out)
{
    ASSERT(type_is_seq(val->ts));
    out->seq = val;
    out->index = klr_build_local_var(bldr, int64_type_spec(), "seq.index");

    if (type_is_tuple(val->ts)) {
        Symbol *_sym = get_symbol_by_id(val->ts->sym_id);
        ASSERT(_sym->kind == SYM_INSTANCE);
        InstanceSymbol *inst_sym = (InstanceSymbol *)_sym;
        int size = vector_size(inst_sym->tp_args);
        KlrValue *_len = klr_const_int(size, int64_type_spec(), MOD);
        out->len = _len;
    } else {
        /* replace seq.len with directly call len func
        Symbol *_sym = get_symbol_by_id(val->ts->sym_id);
        Symbol *fn_sym = stbl_get(_sym->stbl, "len");

        if (!fn_sym) {
            if (_sym->kind == SYM_INSTANCE) {
                fn_sym = get_instance_method((InstanceSymbol *)_sym, "len", ps);
                ASSERT(fn_sym);
            } else {
                UNREACHABLE();
            }
        }

        KlrValue *len_func = get_callable(ps, fn_sym);
        out->len = klr_build_call(bldr, len_func, int64_type_spec(), &val, 1, "");
        */
        out->len = klr_build_len(bldr, val, "");
    }
}

struct IterInfo {
    KlrValue *it_obj;
    Symbol *has_next;
    Symbol *next_strict;
};

static KlrValue *build_has_next_call(KlrBuilder *bldr, Symbol *method, KlrValue *obj,
                                     ParserState *ps)
{
    ASSERT(method->kind == SYM_FUNC || method->kind == SYM_INHERITED);

    KlrValue *args[1];
    args[0] = obj;

    KlrValue *callable = get_callable(ps, method);
    return klr_build_call(bldr, callable, bool_type_spec(), args, 1, "");
}

static KlrValue *build_next_strict_call(KlrBuilder *bldr, Symbol *method, KlrValue *obj,
                                        TypeSpec *ret_ts, ParserState *ps)
{
    ASSERT(ret_ts);
    ASSERT(method->kind == SYM_FUNC || method->kind == SYM_INHERITED);

    KlrValue *args[1];
    args[0] = obj;

    KlrValue *callable = get_callable(ps, method);
    return klr_build_call(bldr, callable, ret_ts, args, 1, "");
}

static void get_iter_info(KlrValue *val, KlrBuilder *bldr, ParserState *ps, struct IterInfo *out)
{
    KlrValue *obj = NULL;
    if (type_is_iterator(val->ts)) {
        obj = val;
    } else if (type_is_iterable(val->ts)) {
        Symbol *iter = get_iter_func(val, "iter", ps);
        obj = build_iter_call(bldr, iter, val, ps);
    } else {
        UNREACHABLE();
    }

    out->has_next = get_iter_func(obj, "has_next", ps);
    out->next_strict = get_iter_func(obj, "next_strict", ps);
    out->it_obj = obj;
}

static void build_loop_iter_cond(KlrBuilder *bldr, struct IterInfo *it_info, KlrBasicBlock *true_bb,
                                 KlrBasicBlock *false_bb, ParserState *ps)
{
    KlrValue *cond = build_has_next_call(bldr, it_info->has_next, it_info->it_obj, ps);
    klr_build_jmp_cond(bldr, cond, true_bb, false_bb);
}

static Symbol *get_loop_var_symbol(ForStmt *s)
{
    ASSERT(vector_size(&s->sym_ids) == 1);
    int *sym_id = vector_get_ptr(&s->sym_ids, 0);
    // '_' binds nothing
    if (*sym_id < 0) return NULL;
    Symbol *sym = get_symbol_by_id(*sym_id);
    ASSERT(sym->kind == SYM_VAR);
    VarSymbol *var_sym = (VarSymbol *)sym;
    ASSERT(var_sym->scope == VAR_SCOPE_LOCAL);
    return sym;
}

// for (x, y) in ... and let (x, y) = ...: unpack the tuple into the vars
static void build_unpack_vars(KlrBuilder *bldr, Vector *sym_ids, KlrValue *elem, ParserState *ps)
{
    Symbol *tuple_sym = get_symbol_by_id(elem->ts->sym_id);
    ASSERT(tuple_sym && tuple_sym->kind == SYM_INSTANCE);
    Vector *elem_types = ((InstanceSymbol *)tuple_sym)->tp_args;

    int size = vector_size(sym_ids);
    for (int i = 0; i < size; i++) {
        int *sym_id = vector_get_ptr(sym_ids, i);
        // '_' binds nothing, skip this field
        if (*sym_id < 0) continue;
        Symbol *sym = get_symbol_by_id(*sym_id);
        ASSERT(sym->kind == SYM_VAR);
        if (sym->flags & SYM_FLAGS_MUTABLE) {
            sym->ir_val = klr_build_local_var(bldr, sym->ts, sym->name);
        } else {
            sym->ir_val = klr_build_local(bldr, sym->ts, sym->name);
        }
        // read the field with its own type, the var may have a given type,
        // e.g. let (a Fly, b int?) = (foo, 1)
        TypeSpec *elem_ts = vector_get(elem_types, i);
        KlrValue *index = klr_const_int(i, int64_type_spec(), MOD);
        KlrValue *val = klr_build_seq_get(bldr, elem, index, elem_ts, "");
        KlrValue *_val = _build_obj_intf_upcast(ps, val, sym->ts, "");
        if (!_val) _val = val;
        klr_builder_end(bldr, ps->scope->bb);
        klr_build_move(bldr, sym->ir_val, _val);
    }
}

// let (a, b) = (x, y): with a tuple literal on the right no tuple is built. All elements are
// evaluated first, then each one is moved into its new variable ('_' binds nothing).
static void emit_ir_tuple_decl_literal(ParserState *ps, TupleDeclStmt *s)
{
    Vector *elems = ((TupleExpr *)s->exp)->vec;
    int size = vector_size(elems);
    ASSERT(size == vector_size(&s->sym_ids));

    // 1. evaluate the elements
    KlrValue *vals[size];
    for (int i = 0; i < size; i++) {
        Expr *e = vector_get(elems, i);
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        vals[i] = e->ir_val;
    }

    // 2. create the variables and move the elements into them
    for (int i = 0; i < size; i++) {
        int *sym_id = vector_get_ptr(&s->sym_ids, i);
        if (*sym_id < 0) continue;
        Symbol *sym = get_symbol_by_id(*sym_id);
        ASSERT(sym->kind == SYM_VAR);

        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        if (sym->flags & SYM_FLAGS_MUTABLE) {
            sym->ir_val = klr_build_local_var(&bldr, sym->ts, sym->name);
        } else {
            sym->ir_val = klr_build_local(&bldr, sym->ts, sym->name);
        }

        // the var may be a trait or optional, e.g. let (a Fly, b int?) = (bird, 1)
        KlrValue *val = _build_obj_intf_upcast(ps, vals[i], sym->ts, "");
        if (!val) val = vals[i];
        klr_builder_end(&bldr, ps->scope->bb);
        klr_build_move(&bldr, sym->ir_val, val);
    }
}

static void emit_ir_tuple_decl(ParserState *ps, Stmt *stmt)
{
    TupleDeclStmt *s = (TupleDeclStmt *)stmt;
    Expr *exp = s->exp;

    // a tuple literal is unpacked without building the tuple
    if (exp->kind == EXPR_TUPLE_KIND && !s->else_block) {
        emit_ir_tuple_decl_literal(ps, s);
        return;
    }

    exp->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, exp);
    if (!exp->ir_val) return;

    KlrValue *tuple = exp->ir_val;

    // let (a, b) = t else { ... }: jump to the else block when 't' is nil, otherwise
    // unpack 't' as a non-optional tuple
    if (s->else_block) {
        KlrValue *fn = CURRENT_FUNC;
        KlrBasicBlock *else_bb = klr_append_block(fn, "let-else");
        KlrBasicBlock *ok_bb = klr_append_block(fn, "let-ok");

        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *cond = klr_build_cmpne(&bldr, tuple, klr_const_none(MOD), "");
        klr_build_jmp_cond(&bldr, cond, ok_bb, else_bb);

        ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "let-else-block");
        sc->bb = else_bb;
        emit_ir_visit_block(ps, s->else_block);
        // the front-end guarantees the block exits
        if (!block_has_terminator(sc->bb)) {
            KlrBuilder _bldr;
            klr_builder_end(&_bldr, sc->bb);
            klr_build_jmp(&_bldr, ok_bb);
        }
        exit_scope(ps);

        ps->scope->bb = ok_bb;
        klr_builder_end(&bldr, ok_bb);
        KlrValue *val = klr_build_local(&bldr, exp->ts->opt.src, "");
        klr_build_move(&bldr, val, tuple);
        tuple = val;
    }

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    build_unpack_vars(&bldr, &s->sym_ids, tuple, ps);
}

static void build_loop_range_cond(KlrBuilder *bldr, KlrValue *range_cur,
                                  struct RangeInfo *range_info, KlrBasicBlock *true_bb,
                                  KlrBasicBlock *false_bb, ParserState *ps)
{
    KlrValue *zero = klr_const_int(0, int64_type_spec(), MOD);
    KlrValue *cond = klr_build_cmpgt(bldr, range_info->step, zero, "");
    KlrValue *fwd = klr_build_cmplt(bldr, range_cur, range_info->end, "");
    KlrValue *back = klr_build_cmpgt(bldr, range_cur, range_info->end, "");
    KlrValue *loop_cond = klr_build_select(bldr, cond, fwd, back, "");
    klr_build_jmp_cond(bldr, loop_cond, true_bb, false_bb);
}

/*
 * The loop-cond / loop-cond-incr blocks are synthesized control flow with no
 * source expression of their own, so their instructions carry no loc. Without
 * one the debugger's pc->line lookup (largest lineinfo pc <= current pc) maps
 * the back-edge target to a stale line before the loop, producing a phantom
 * backward stop on every iteration. Tag them with the `for` statement's line so
 * each iteration stops at the loop header, as a source-level debugger should.
 */
static void set_loop_ctrl_loc(ParserState *ps, KlrBasicBlock *bb, Loc loc)
{
    // debug-only (-g): without it the lineinfo keeps the source-expression
    // density used by exception tracebacks, not debugger stop points
    KlrInsn *insn;
    insn_foreach(insn, bb) {
        klr_set_dbginfo(ps, (KlrValue *)insn, loc);
    }
}

/*
header:                    ;; initialize（range or iterator）
    %state = new(...)
    jmp cond

cond:                      ;; don't generate variables
    %has = call has_next(%state)
    jmp_if %has, body, end

body:                      ;; generate tmp variables
    %0 = local xxx
    %i = call next(%state)
    move %0 ,%i
    call print, %0
    jmp cond

end:
*/
static void emit_ir_for_stmt(ParserState *ps, Stmt *stmt)
{
    KlrModule *m = ps->pm->m;
    KlrValue *fn = CURRENT_FUNC;
    ForStmt *s = (ForStmt *)stmt;

    KlrBasicBlock *loop_header = klr_append_block(fn, "loop-header");
    KlrBasicBlock *loop_cond = klr_append_block(fn, "loop-cond");
    KlrBasicBlock *loop_body = klr_append_block(fn, "loop-body");
    KlrBasicBlock *loop_cond_incr = klr_append_block(fn, "loop-cond-incr");
    KlrBasicBlock *loop_end = klr_append_block(fn, "loop-end");
    KlrValue *range_cur = NULL;
    struct RangeInfo range_info = { 0 };
    Symbol *range_sym = NULL;
    struct SeqInfo seq_info = { 0 };
    struct IterInfo it_info = { 0 };
    int which = 0;
#define GEN_RANGE    1
#define GEN_SEQ      2
#define GEN_ITERATOR 3

    // current block jmp to loop header
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp(&bldr, loop_header);

    // loop-header
    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "loop-header");
    sc->bb = loop_header;

    Expr *it = s->iterable;
    it->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, it);
    if (!it->ir_val) return;

    // check value is Range, Tuple, Array, List or Iterator
    KlrValue *it_val = it->ir_val;
    if (klr_is_param(it_val)) {
        if (type_is_range(it_val->ts)) {
            which = GEN_RANGE;
            klr_builder_end(&bldr, sc->bb);
            get_range_info(it_val, &bldr, ps, &range_info);
        } else if (type_is_seq(it_val->ts)) {
            which = GEN_SEQ;
            klr_builder_end(&bldr, sc->bb);
            get_seq_info(it_val, &bldr, ps, &seq_info);
        } else if (type_is_iter(it_val->ts)) {
            which = GEN_ITERATOR;
            klr_builder_end(&bldr, sc->bb);
            get_iter_info(it_val, &bldr, ps, &it_info);
        } else {
            UNREACHABLE();
        }
    } else if (klr_is_local(it_val)) {
        KlrInsn *local = (KlrInsn *)it_val;
        if (type_is_range(it_val->ts)) {
            which = GEN_RANGE;
            klr_builder_end(&bldr, sc->bb);
            get_range_info(it_val, &bldr, ps, &range_info);
        } else if (type_is_seq(it_val->ts)) {
            which = GEN_SEQ;
            klr_builder_end(&bldr, sc->bb);
            get_seq_info(it_val, &bldr, ps, &seq_info);
        } else if (type_is_iter(it_val->ts)) {
            which = GEN_ITERATOR;
            klr_builder_end(&bldr, sc->bb);
            get_iter_info(it_val, &bldr, ps, &it_info);
        } else {
            UNREACHABLE();
        }
    } else if (klr_is_insn(it_val)) {
        KlrInsn *insn = (KlrInsn *)it_val;
        if (is_new_range(insn, &range_info, ps)) {
            which = GEN_RANGE;
            klr_erase_insn(insn);
        } else if (type_is_range(it_val->ts)) {
            which = GEN_RANGE;
            klr_builder_end(&bldr, sc->bb);
            get_range_info(it_val, &bldr, ps, &range_info);
        } else if (type_is_seq(it_val->ts)) {
            which = GEN_SEQ;
            klr_builder_end(&bldr, sc->bb);
            get_seq_info(it_val, &bldr, ps, &seq_info);
        } else if (type_is_iter(it_val->ts)) {
            which = GEN_ITERATOR;
            klr_builder_end(&bldr, sc->bb);
            get_iter_info(it_val, &bldr, ps, &it_info);
        } else {
            UNREACHABLE();
        }
    } else if (klr_is_const(it_val)) {
        if (type_is_range(it_val->ts)) {
            which = GEN_RANGE;
            KlrConst *kc = (KlrConst *)it_val;
            KlrValue **items = VECTOR_ITEMS(kc->list, KlrValue *);
            range_info.start = items[0];
            range_info.end = items[1];
            range_info.step = items[2];
        } else if (type_is_seq(it_val->ts)) {
            which = GEN_SEQ;
            klr_builder_end(&bldr, sc->bb);
            get_seq_info(it_val, &bldr, ps, &seq_info);
        } else {
            UNREACHABLE();
        }
    } else {
        UNREACHABLE();
    }

    klr_builder_end(&bldr, sc->bb);

    if (which == GEN_RANGE) {
        Symbol *sym = get_loop_var_symbol(s);
        if (!sym) {
            // 'for _ in range', a hidden counter is still needed
            range_cur = klr_build_local_var(&bldr, s->elem_ts, "range.cur");
        } else {
            if (sym->flags & SYM_FLAGS_MUTABLE) {
                sym->ir_val = klr_build_local_var(&bldr, sym->ts, sym->name);
            } else {
                sym->ir_val = klr_build_local(&bldr, sym->ts, sym->name);
            }
            range_cur = sym->ir_val;
        }
        klr_build_move(&bldr, range_cur, range_info.start);
    } else if (which == GEN_SEQ) {
        // v is generated in loop body, i is generated in loop header.
        // initialize index to 0
        KlrValue *zero = klr_const_int(0, int64_type_spec(), MOD);
        klr_build_move(&bldr, seq_info.index, zero);
    } else if (which == GEN_ITERATOR) {
        // nothing to do
        // no need to generate codes in 'cond_header' block
        /*
        header:
            %it = call iter() if obj is Iterable (get_iter_info will handle this)
            // no need gen call iter() if obj is Iterator
        cond:
            %0 = call hash_next
            jmp_true body, end
        body:
            %var = local i64
            %1 = call next_strict
            move %var, %1
            ....
            %0 = call hash_next
            jmp_true body, end
        end:
        */
    } else {
        UNREACHABLE();
    }

    klr_build_jmp(&bldr, loop_cond);

    exit_scope(ps);

    // loop-cond
    sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "loop-cond");
    sc->bb = loop_cond;

    if (which == GEN_RANGE) {
        klr_builder_end(&bldr, sc->bb);
        build_loop_range_cond(&bldr, range_cur, &range_info, loop_body, loop_end, ps);
    } else if (which == GEN_SEQ) {
        klr_builder_end(&bldr, sc->bb);
        KlrValue *cond = klr_build_cmpge(&bldr, seq_info.index, seq_info.len, "");
        klr_build_jmp_cond(&bldr, cond, loop_end, loop_body);
    } else if (which == GEN_ITERATOR) {
        klr_builder_end(&bldr, sc->bb);
        build_loop_iter_cond(&bldr, &it_info, loop_body, loop_end, ps);
    } else {
        UNREACHABLE();
    }

    set_loop_ctrl_loc(ps, loop_cond, stmt->loc);

    exit_scope(ps);

    // loop-body
    sc = enter_scope(ps, SCOPE_BLOCK, FOR_BLOCK, "for-block");
    sc->bb = loop_body;

    // save continue_bb and break_bb for `break` and `continue`
    sc->continue_bb = loop_cond_incr;
    sc->break_bb = loop_end;

    if (which == GEN_SEQ) {
        klr_builder_end(&bldr, sc->bb);
        if (vector_size(&s->sym_ids) > 1) {
            KlrValue *elem = klr_build_seq_get(&bldr, seq_info.seq, seq_info.index, s->elem_ts, "");
            build_unpack_vars(&bldr, &s->sym_ids, elem, ps);
        } else {
            Symbol *sym = get_loop_var_symbol(s);
            // 'for _ in seq' binds nothing, no need to get the element
            if (sym) {
                if (sym->flags & SYM_FLAGS_MUTABLE) {
                    sym->ir_val = klr_build_local_var(&bldr, sym->ts, sym->name);
                } else {
                    sym->ir_val = klr_build_local(&bldr, sym->ts, sym->name);
                }
                KlrValue *_val =
                    klr_build_seq_get(&bldr, seq_info.seq, seq_info.index, sym->ts, "");
                klr_build_move(&bldr, sym->ir_val, _val);
            }
        }
    } else if (which == GEN_ITERATOR) {
        klr_builder_end(&bldr, sc->bb);
        if (vector_size(&s->sym_ids) > 1) {
            KlrValue *elem =
                build_next_strict_call(&bldr, it_info.next_strict, it_info.it_obj, s->elem_ts, ps);
            build_unpack_vars(&bldr, &s->sym_ids, elem, ps);
        } else {
            Symbol *sym = get_loop_var_symbol(s);
            if (!sym) {
                // 'for _ in iter', still call next_strict to advance the iterator
                build_next_strict_call(&bldr, it_info.next_strict, it_info.it_obj, s->elem_ts, ps);
            } else {
                // create local variable
                sym->ir_val = klr_build_local_var(&bldr, sym->ts, sym->name);
                KlrValue *next_val =
                    build_next_strict_call(&bldr, it_info.next_strict, it_info.it_obj, sym->ts, ps);
                klr_build_move(&bldr, sym->ir_val, next_val);
            }
        }
    }

    emit_ir_visit_block(ps, s->block);

    // a body that ends in break, continue or return has already left
    if (!block_has_terminator(ps->scope->bb)) {
        klr_builder_end(&bldr, ps->scope->bb);
        klr_build_jmp(&bldr, loop_cond_incr);
    }

    // add jmp to loop_cond block in loop_cond_incr
    if (which == GEN_RANGE) {
        klr_builder_end(&bldr, loop_cond_incr);
        KlrValue *tmp = klr_build_add(&bldr, range_cur, range_info.step, "");
        klr_build_move(&bldr, range_cur, tmp);
        klr_build_jmp(&bldr, loop_cond);
    } else if (which == GEN_SEQ) {
        klr_builder_end(&bldr, loop_cond_incr);
        KlrValue *one = klr_const_int(1, int64_type_spec(), MOD);
        KlrValue *tmp = klr_build_add(&bldr, seq_info.index, one, "");
        klr_build_move(&bldr, seq_info.index, tmp);
        klr_build_jmp(&bldr, loop_cond);
    } else if (which == GEN_ITERATOR) {
        klr_builder_end(&bldr, loop_cond_incr);
        klr_build_jmp(&bldr, loop_cond);
    } else {
        UNREACHABLE();
    }

    set_loop_ctrl_loc(ps, loop_cond_incr, stmt->loc);

    exit_scope(ps); // exit loop body block

    ps->scope->bb = loop_end;
}

/* A bare `{ ... }` only opens a scope: its statements go on in the current block, and the block
 * where they end (moved on by a nested if / while) becomes the outer one's current block. */
static void emit_ir_block(ParserState *ps, Stmt *stmt)
{
    KlrBasicBlock *cur = ps->scope->bb;
    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "block");
    BlockStmt *s = (BlockStmt *)stmt;
    sc->bb = cur;
    emit_ir_visit_block(ps, s->stmts);
    KlrBasicBlock *last = sc->bb;
    exit_scope(ps);
    ps->scope->bb = last;
}

static void emit_ir_simple_assignment(ParserState *ps, Expr *lhs, Expr *rhs, Loc loc)
{
    // a class value assigned to a trait-typed target is made an interface value first
    // (an index store's own type is the index's, the value type is kept apart)
    TypeSpec *target_ts = lhs->ts;
    if (lhs->kind == EXPR_INDEX_KIND) target_ts = ((IndexExpr *)lhs)->value_ts;
    KlrValue *rhs_val = NULL;
    if (target_ts) rhs_val = _build_obj_intf_upcast(ps, rhs->ir_val, target_ts, "");
    if (!rhs_val) rhs_val = rhs->ir_val;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *store = NULL;
    KlrValue *val = lhs->ir_val;
    if (val->kind == KLR_VALUE_GLOBAL) {
        store = klr_build_set_global(&bldr, val, rhs_val);
    } else if (val->kind == KLR_VALUE_EXT_GLOBAL) {
        store = klr_build_set_global(&bldr, val, rhs_val);
    } else if (val->kind == KLR_VALUE_FIELD) {
        if (lhs->kind == EXPR_DOT_KIND) {
            Expr *obj = ((DotExpr *)lhs)->lhs;
            Symbol *sym = obj->sym;
            store = klr_build_set_field(&bldr, obj->ir_val, val, rhs_val);
        } else if (lhs->kind == EXPR_ID_KIND) {
            KlrValue *self = METHOD_SELF;
            store = klr_build_set_field(&bldr, self, val, rhs_val);
        } else {
            UNREACHABLE();
        }
    } else if (val->kind == KLR_VALUE_INDEX) {
        KlrIndexInfo *index_info = (KlrIndexInfo *)val;
        if (index_info->which == KLR_SEQ_SET) {
            store = klr_build_seq_set(&bldr, index_info->obj, index_info->index, rhs_val);
        } else if (index_info->which == KLR_SLICE_SET) {
            store = klr_build_slice_set(&bldr, index_info->obj, index_info->index, rhs_val);
        } else {
            UNREACHABLE();
        }
    } else {
        store = klr_build_move(&bldr, val, rhs_val);
    }

    /*
     * the assignment line is a debugger stop point, emitted only under -g.
     * A store whose RHS emits no insn of its own (`x = param`, `b = a`)
     * otherwise carries no loc at all, leaving e.g. an __init__ body of
     * plain field stores without any lineinfo (issue-174).
     */
    if (store) {
        klr_set_dbginfo(ps, store, loc);
    }
}

static void emit_ir_inplace_assignment(ParserState *ps, AssignStmt *s)
{
    Expr *lhs = s->lhs;
    Expr *rhs = s->rhs;

    KlrValue *val = NULL;

    if (s->bin_exp) {
        /*
         * lhs and rhs were already emitted by emit_ir_assignment; the lhs node
         * is shared with bin_exp, so build the binary from their values instead
         * of re-visiting it, which would evaluate a side-effecting lhs twice.
         */
        val = emit_ir_binary_values(ps, s->bin_exp, lhs->ir_val, rhs->ir_val);
        if (!val) return;
    } else {
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        KlrValue *args[] = { lhs->ir_val, rhs->ir_val };
        KlrValue *callable = get_callable(ps, (Symbol *)s->fn_sym);
        val = klr_build_call(&bldr, callable, s->fn_sym->ret, args, 2, "");
        SET_IR_LOC(val, s);
    }

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *store = NULL;
    if (lhs->kind == EXPR_DOT_KIND) {
        DotExpr *dot = (DotExpr *)lhs;
        KlrValue *obj = lhs->arg;
        KlrValue *field = get_field_ir_value(dot->lhs->ts, dot->id.name);
        store = klr_build_set_field(&bldr, obj, field, val);
    } else if (lhs->kind == EXPR_INDEX_KIND) {
        KlrIndexInfo *info = (KlrIndexInfo *)lhs->arg;
        /* the parser rejects slice targets, so only seq_set is reachable */
        ASSERT(info->which == KLR_SEQ_SET);
        store = klr_build_seq_set(&bldr, info->obj, info->index, val);
    } else {
        /* a variable target, possibly narrowed: the storage is the origin's */
        Symbol *sym = lhs->sym;
        if (sym && sym->kind == SYM_SHADOW_VAR) sym = ((ShadowVarSymbol *)sym)->origin;
        if (sym && sym->kind == SYM_VAR) {
            VarSymbol *var_sym = (VarSymbol *)sym;
            if (var_sym->scope == VAR_SCOPE_FIELD) {
                store = klr_build_set_field(&bldr, METHOD_SELF, var_sym->ir_val, val);
            } else if (var_sym->scope == VAR_SCOPE_GLOBAL) {
                store = klr_build_set_global(&bldr, var_sym->ir_val, val);
            } else {
                store = klr_build_move(&bldr, var_sym->ir_val, val);
            }
        } else if (lhs->ir_val->kind == KLR_VALUE_GLOBAL ||
                   lhs->ir_val->kind == KLR_VALUE_EXT_GLOBAL) {
            store = klr_build_set_global(&bldr, lhs->ir_val, val);
        } else {
            store = klr_build_move(&bldr, lhs->ir_val, val);
        }
    }

    // the inplace-assignment line is a debugger stop point (-g only, issue-174)
    if (store) {
        klr_set_dbginfo(ps, store, s->loc);
    }
}

static void emit_ir_assignment(ParserState *ps, Stmt *stmt)
{
    AssignStmt *s = (AssignStmt *)stmt;
    AssignOpKind op = s->op;
    Expr *lhs = s->lhs;
    Expr *rhs = s->rhs;

    if (op == OP_ASSIGN) {
        rhs->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, rhs);
        lhs->ctx = EXPR_CTX_STORE;
        emit_ir_visit_expr(ps, lhs);
        if (!lhs->ir_val || !rhs->ir_val) return;
        emit_ir_simple_assignment(ps, lhs, rhs, stmt->loc);
    } else {
        /*
         * Compound assignment evaluates the target first (object, index and
         * the old value), then the RHS, matching Python/Go left-to-right
         * order; the store reuses both already-evaluated values (issue-110).
         */
        lhs->ctx = EXPR_CTX_LOAD_STORE;
        emit_ir_visit_expr(ps, lhs);
        rhs->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, rhs);
        if (!lhs->ir_val || !rhs->ir_val) return;
        emit_ir_inplace_assignment(ps, s);
    }
}

// (a, b) = t: store 'val' into the target, a variable only (local, global or
// a field through 'self')
static void build_tuple_target_store(ParserState *ps, Expr *target, KlrValue *val, Loc loc)
{
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    KlrValue *store = NULL;
    KlrValue *var = target->ir_val;
    if (var->kind == KLR_VALUE_GLOBAL || var->kind == KLR_VALUE_EXT_GLOBAL) {
        store = klr_build_set_global(&bldr, var, val);
    } else if (var->kind == KLR_VALUE_FIELD) {
        store = klr_build_set_field(&bldr, METHOD_SELF, var, val);
    } else {
        store = klr_build_move(&bldr, var, val);
    }

    // the tuple-assignment line is a debugger stop point (-g only, issue-174)
    if (store) {
        klr_set_dbginfo(ps, store, loc);
    }
}

// (a, b) = (x, y): with a tuple literal on the right no tuple is built. All elements are
// evaluated before any target is stored, and an element that reads a local variable is
// copied into a temp first, so (a, b) = (b, a) swaps instead of storing 'b' twice.
static void emit_ir_tuple_assign_literal(ParserState *ps, TupleAssignStmt *s)
{
    Vector *elems = ((TupleExpr *)s->rhs)->vec;
    Vector *targets = ((TupleExpr *)s->lhs)->vec;
    int size = vector_size(elems);
    ASSERT(size == vector_size(targets));

    // 1. evaluate the elements, a local is copied as a later store may overwrite it
    KlrValue *vals[size];
    for (int i = 0; i < size; i++) {
        Expr *e = vector_get(elems, i);
        e->ctx = EXPR_CTX_LOAD;
        emit_ir_visit_expr(ps, e);
        if (!e->ir_val) return;
        KlrValue *val = e->ir_val;
        if (klr_is_local(val)) {
            KlrBuilder bldr;
            klr_builder_end(&bldr, ps->scope->bb);
            KlrValue *tmp = klr_build_local(&bldr, val->ts, "");
            klr_build_move(&bldr, tmp, val);
            val = tmp;
        }
        vals[i] = val;
    }

    // 2. store each element into its target, the target may be a trait or optional
    for (int i = 0; i < size; i++) {
        Expr *target = vector_get(targets, i);
        KlrValue *val = _build_obj_intf_upcast(ps, vals[i], target->ts, "");
        if (!val) val = vals[i];

        target->ctx = EXPR_CTX_STORE;
        emit_ir_visit_expr(ps, target);
        if (!target->ir_val) return;
        build_tuple_target_store(ps, target, val, s->loc);
    }
}

// (a, b) = t: read each element of the tuple and store it into its target
static void emit_ir_tuple_assign(ParserState *ps, Stmt *stmt)
{
    TupleAssignStmt *s = (TupleAssignStmt *)stmt;
    Expr *rhs = s->rhs;

    // a tuple literal is unpacked without building the tuple
    if (rhs->kind == EXPR_TUPLE_KIND) {
        emit_ir_tuple_assign_literal(ps, s);
        return;
    }

    rhs->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, rhs);
    if (!rhs->ir_val) return;

    KlrValue *tuple = rhs->ir_val;
    Symbol *tuple_sym = get_symbol_by_id(tuple->ts->sym_id);
    ASSERT(tuple_sym && tuple_sym->kind == SYM_INSTANCE);
    Vector *elem_types = ((InstanceSymbol *)tuple_sym)->tp_args;

    Vector *targets = ((TupleExpr *)s->lhs)->vec;
    for (int i = 0; i < vector_size(targets); i++) {
        Expr *target = vector_get(targets, i);

        // read the element with its own type, the target may be a trait or optional
        KlrBuilder bldr;
        klr_builder_end(&bldr, ps->scope->bb);
        TypeSpec *elem_ts = vector_get(elem_types, i);
        KlrValue *index = klr_const_int(i, int64_type_spec(), MOD);
        KlrValue *val = klr_build_seq_get(&bldr, tuple, index, elem_ts, "");
        KlrValue *_val = _build_obj_intf_upcast(ps, val, target->ts, "");
        if (!_val) _val = val;

        target->ctx = EXPR_CTX_STORE;
        emit_ir_visit_expr(ps, target);
        if (!target->ir_val) return;
        build_tuple_target_store(ps, target, _val, stmt->loc);
    }
}

static void emit_ir_break(ParserState *ps, Stmt *stmt)
{
    ParserScope *sc = find_loop_scope(ps);
    // The front-end should guarantee that break statement is always inside a
    // loop, so sc should never be NULL here.
    ASSERT(sc);
    ASSERT(sc->break_bb);
    build_with_exits(ps, sc);
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp(&bldr, sc->break_bb);

    // after jmp to break_bb, the code is unreachable, we can append a new block
    // to avoid generating ir for unreachable code ps->scope->bb =
    // klr_append_block(CURRENT_FUNC, "dead.code");

    // The front-end will guarantee that there is no code after break statement,
    // so we don't need to append a new block here, just set current block to
    // NULL to avoid generating ir for unreachable code If the front-end allows
    // code after break statement in the future, we can uncomment the above line
    // to append a new block for unreachable code ps->scope->bb = NULL;
}

static void emit_ir_continue(ParserState *ps, Stmt *stmt)
{
    ParserScope *sc = find_loop_scope(ps);
    // The front-end should guarantee that continue statement is always inside a
    // loop, so sc should never be NULL here.
    ASSERT(sc);
    ASSERT(sc->continue_bb);
    build_with_exits(ps, sc);
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp(&bldr, sc->continue_bb);

    // after jmp to continue_bb, the code is unreachable, we can append a new
    // block to avoid generating ir for unreachable code ps->scope->bb =
    // klr_append_block(CURRENT_FUNC, "dead.code");

    // The front-end will guarantee that there is no code after continue
    // statement, so we don't need to append a new block here, just set current
    // block to NULL to avoid generating ir for unreachable code If the
    // front-end allows code after continue statement in the future, we can
    // uncomment the above line to append a new block for unreachable code
    // ps->scope->bb = NULL;
}

/*
with r { body }             with v = expr { body }
-->                         -->
call __enter__(%r)          %v = local [immutable]
body                        move %v, expr
call __exit__(%r)           call __enter__(%v)
                            body
                            call __exit__(%v)

with let v = expr { body } else { other }
-->
%v = local [immutable] R
move %v, expr
branch (expr != nil), with-then, with-else
with-then: call __enter__(%v); body; call __exit__(%v)
with-else: other                (no __enter__ / __exit__)

Any other expression of 'with expr' is read once into the hidden local '%with.res'.
'with r' calls the methods on a param or a local directly: 'r' is shadowed by an immutable
name in the block, it cannot change there. A global is read once into a hidden local, a
function called in the block may assign another object to it.
'return', 'break' and 'continue' in body call '__exit__' before they jump.
*/
static void emit_ir_with_stmt(ParserState *ps, Stmt *stmt)
{
    KlrValue *fn = CURRENT_FUNC;
    WithStmt *s = (WithStmt *)stmt;
    Expr *exp = s->exp;
    Symbol *sym = s->sym;

    exp->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, exp);
    if (!exp->ir_val) return;

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);

    KlrValue *val = exp->ir_val;
    KlrValue *res = val;
    if (s->is_ref && (klr_is_param(val) || klr_is_local(val))) {
        // with r: the variable itself
    } else {
        // with v = expr, with let v = expr: 'v' is typed as the unwrapped resource
        char *name = s->is_ref ? "with.res" : sym->name;
        res = klr_build_local(&bldr, sym->ts, name);
        klr_build_move(&bldr, res, val);
    }
    sym->ir_val = res;

    KlrBasicBlock *with_end = klr_append_block(fn, "with-end");

    // with let: nil skips the block, '__enter__' and '__exit__', and runs the else block
    KlrBasicBlock *with_else = NULL;
    if (s->is_let) {
        KlrBasicBlock *with_then = klr_append_block(fn, "with-then");
        with_else = klr_append_block(fn, "with-else");
        KlrValue *cond = klr_build_cmpne(&bldr, val, klr_const_none(MOD), "");
        klr_build_jmp_cond(&bldr, cond, with_then, with_else);
        klr_builder_end(&bldr, with_then);
    }

    KlrValue *args[1] = { res };
    KlrValue *enter = get_callable(ps, s->enter);
    klr_build_call(&bldr, enter, no_type_spec(), args, 1, "");

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, WITH_BLOCK, "with-block");
    sc->bb = bldr.bb;
    sc->with_res = res;
    sc->with_exit = s->exit;

    emit_ir_visit_block(ps, s->block);

    if (!block_has_terminator(sc->bb)) {
        build_with_exit(ps, sc);
        KlrBuilder _bldr;
        klr_builder_end(&_bldr, sc->bb);
        klr_build_jmp(&_bldr, with_end);
    }

    exit_scope(ps);

    if (with_else) {
        // the else block is not a 'with' block: its jumps call no '__exit__'
        ParserScope *_sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "with-else-block");
        _sc->bb = with_else;
        if (s->else_block) emit_ir_visit_block(ps, s->else_block);
        if (!block_has_terminator(_sc->bb)) {
            KlrBuilder _bldr;
            klr_builder_end(&_bldr, _sc->bb);
            klr_build_jmp(&_bldr, with_end);
        }
        exit_scope(ps);
    }

    ps->scope->bb = with_end;
}

/*
let v = xxx
if v != null {
    ...
} else {
    ...
}
*/
static void emit_ir_if_let_stmt(ParserState *ps, Stmt *stmt)
{
    KlrValue *fn = CURRENT_FUNC;

    IfLetStmt *s = (IfLetStmt *)stmt;
    Expr *cond = s->cond;
    Symbol *var_sym = s->sym;

    cond->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, cond);
    if (!cond->ir_val) return;

    KlrBasicBlock *if_then = klr_append_block(fn, "if-then");
    KlrBasicBlock *if_else = klr_append_block(fn, "if-else");
    KlrBasicBlock *if_end = klr_append_block(fn, "if-end");

    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    var_sym->ir_val = klr_build_local(&bldr, var_sym->ts, var_sym->name);
    klr_build_move(&bldr, var_sym->ir_val, cond->ir_val);

    KlrValue *_cond = klr_build_cmpne(&bldr, cond->ir_val, klr_const_none(MOD), "");
    klr_build_jmp_cond(&bldr, _cond, if_then, if_else);

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, IF_BLOCK, "if-block");
    sc->bb = if_then;
    emit_ir_visit_block(ps, s->block);

    if (!block_has_terminator(sc->bb)) {
        KlrBuilder _bldr;
        klr_builder_end(&_bldr, sc->bb);
        klr_build_jmp(&_bldr, if_end);
    }

    exit_scope(ps);

    if (s->_else) {
        ParserScope *_sc = enter_scope(ps, SCOPE_BLOCK, ELSE_BLOCK, "else-block");
        _sc->bb = if_else;

        if (s->_else->kind == STMT_BLOCK_KIND) {
            emit_ir_visit_block(ps, ((BlockStmt *)s->_else)->stmts);
        } else if (s->_else->kind == STMT_IF_KIND) {
            emit_ir_if_stmt(ps, s->_else);
        } else {
            emit_ir_if_let_stmt(ps, s->_else);
        }

        if (!block_has_terminator(_sc->bb)) {
            KlrBuilder _bldr;
            klr_builder_end(&_bldr, _sc->bb);
            klr_build_jmp(&_bldr, if_end);
        }

        exit_scope(ps);
    } else {
        KlrBuilder _bldr;
        klr_builder_end(&_bldr, if_else);
        klr_build_jmp(&_bldr, if_end);
    }

    ps->scope->bb = if_end;
}

static void build_while_let_cond(ParserState *ps, Symbol *var_sym, Expr *cond, KlrBasicBlock *body,
                                 KlrBasicBlock *end)
{
    cond->ctx = EXPR_CTX_LOAD;
    emit_ir_visit_expr(ps, cond);
    if (!cond->ir_val) return;

    KlrBasicBlock *bb = ps->scope->bb;
    KlrBuilder bldr;
    klr_builder_end(&bldr, bb);
    klr_build_move(&bldr, var_sym->ir_val, cond->ir_val);

    KlrValue *_cond = klr_build_cmpne(&bldr, cond->ir_val, klr_const_none(MOD), "");
    klr_build_jmp_cond(&bldr, _cond, body, end);
}

/*
let x = xxx
while x != null {
    x = xxx
}
*/
static void emit_ir_while_let_stmt(ParserState *ps, Stmt *stmt)
{
    KlrValue *fn = CURRENT_FUNC;

    WhileLetStmt *s = (WhileLetStmt *)stmt;
    Expr *cond = s->cond;
    Symbol *var_sym = s->sym;

    KlrBasicBlock *while_cond = klr_append_block(fn, "while-cond");
    KlrBasicBlock *while_body = klr_append_block(fn, "while-body");
    KlrBasicBlock *while_end = klr_append_block(fn, "while-end");

    // current block jmp to cond block
    KlrBuilder bldr;
    klr_builder_end(&bldr, ps->scope->bb);
    klr_build_jmp(&bldr, while_cond);

    ParserScope *sc = enter_scope(ps, SCOPE_BLOCK, ONLY_BLOCK, "while-cond");
    sc->bb = while_cond;

    // create local & build condition
    klr_builder_end(&bldr, sc->bb);
    var_sym->ir_val = klr_build_local_var(&bldr, var_sym->ts, var_sym->name);
    build_while_let_cond(ps, var_sym, cond, while_body, while_end);

    exit_scope(ps);

    sc = enter_scope(ps, SCOPE_BLOCK, WHILE_BLOCK, "while-block");
    sc->bb = while_body;

    // save continue_bb and break_bb for `break` and `continue`
    sc->continue_bb = while_cond;
    sc->break_bb = while_end;

    emit_ir_visit_block(ps, s->block);

    // add jmp to cond block
    if (!block_has_terminator(sc->bb)) {
        build_while_let_cond(ps, var_sym, cond, while_body, while_end);
    }

    exit_scope(ps);

    ps->scope->bb = while_end;
}

// an enum emits nothing: its members are folded into int64 constants at their use
static void emit_ir_enum_decl(ParserState *ps, Stmt *stmt)
{
    // nothing to do.
}

// a type alias emits nothing: it is expanded to its target type at its use site
static void emit_ir_type_alias(ParserState *ps, Stmt *stmt)
{
    // nothing to do.
}

static void emit_ir_stmt(ParserState *ps, Stmt *stmt)
{
    if (!stmt) return;

    /* if errors is greater than MAX_ERRORS, stop parsing */
    if (ps->errors >= MAX_ERRORS) return;

    /* clang-format off */
    static void (*handlers[STMT_MAX_KIND])(ParserState *, Stmt *) = {
        [STMT_IMPORT_KIND]    = emit_ir_import,
        [STMT_LINK_KIND]      = emit_ir_link,
        [STMT_VAR_KIND]       = emit_ir_var_decl,
        [STMT_FUNC_KIND]      = emit_ir_func_decl,
        [STMT_CLASS_KIND]     = emit_ir_class,
        [STMT_TRAIT_KIND]     = emit_ir_trait,
        [STMT_RETURN_KIND]    = emit_ir_return,
        [STMT_ASSIGN_KIND]    = emit_ir_assignment,
        [STMT_BREAK_KIND]     = emit_ir_break,
        [STMT_CONTINUE_KIND]  = emit_ir_continue,
        [STMT_EXPR_KIND]      = emit_ir_expr,
        [STMT_BLOCK_KIND]     = emit_ir_block,
        [STMT_IF_KIND]        = emit_ir_if_stmt,
        [STMT_WHILE_KIND]     = emit_ir_while_stmt,
        [STMT_FOR_KIND]       = emit_ir_for_stmt,
        [STMT_SWITCH_KIND]    = emit_ir_switch,
        [STMT_IF_LET_KIND]    = emit_ir_if_let_stmt,
        [STMT_WHILE_LET_KIND] = emit_ir_while_let_stmt,
        [STMT_WITH_KIND]      = emit_ir_with_stmt,
        [STMT_TUPLE_DECL_KIND] = emit_ir_tuple_decl,
        [STMT_TUPLE_ASSIGN_KIND] = emit_ir_tuple_assign,
        [STMT_ENUM_KIND]      = emit_ir_enum_decl,
        [STMT_TYPE_ALIAS_KIND] = emit_ir_type_alias,
    };
    /* clang-format on */

    handlers[stmt->kind](ps, stmt);
}

static void _add_global(KlrModule *m, VarDeclStmt *var)
{
    VarSymbol *sym = (VarSymbol *)var->sym;
    int mut = var->which == VAR_DECL_VAR ? 1 : 0;
    int konst = var->which == VAR_DECL_CONST ? 1 : 0;
    KlrValue *gvar = klr_add_global(m, sym->ts, var->id.name, mut, konst);
    sym->ir_val = gvar;
}

// declare an IR function from its symbol's signature
static KlrValue *_declare_func(KlrModule *m, FuncSymbol *sym, char *name)
{
    KlrValue *fval = klr_add_func(m, sym->ret, sym->ts, name);

    KlrValue *param;
    ArgInfo *arg;
    vector_foreach(arg, sym->params) {
        param = klr_func_add_param(fval, arg->ts, arg->name);
        if (arg->sym) arg->sym->ir_val = param;
    }

    sym->ir_val = fval;
    return fval;
}

static void _declare_func_and_specialized(KlrModule *m, FuncDeclStmt *fn, ParserModule *pm)
{
    _declare_func(m, (FuncSymbol *)fn->sym, fn->id.name);

    if (!has_specialized_meta((Stmt *)fn)) return;

    // Declare the specialized functions now, so that calls emitted before the
    // generic body can reference them; their bodies are cloned in
    // emit_specialized_funcs() after all bodies are emitted.
    Vector *tp_args;
    vector_foreach(tp_args, get_specialized_types_list((Stmt *)fn)) {
        char *mangled_name = mangle_func_name(fn->id.name, tp_args);
        Symbol *spec_sym = stbl_get(pm->stbl, mangled_name);
        ASSERT(spec_sym && spec_sym->kind == SYM_FUNC);
        _declare_func(m, (FuncSymbol *)spec_sym, mangled_name);
    }
}

// the specialized or hand-written func, e.g. 'twice_int64', a call to generic func 'callee' with
// concrete 'tp_args' is routed to, the same lookup as find_or_add_func_instance(); NULL if none
static KlrValue *resolve_specialized_call(KlrValue *callee, Vector *tp_args, void *ctx)
{
    ParserState *ps = ctx;

    // a method is never routed: the specialized funcs are top-level, see
    // find_or_add_func_instance()
    if (callee->kind == KLR_VALUE_FUNC && ((KlrFunc *)callee)->klass) return NULL;
    if (callee->kind == KLR_VALUE_EXT_FUNC && ((KlrExtFunc *)callee)->klass) return NULL;

    char *mangled_name = mangle_func_name(callee->name, tp_args);

    if (callee->kind == KLR_VALUE_FUNC) {
        Symbol *sym = stbl_get(ps->pm->stbl, mangled_name);
        if (!sym || sym->kind != SYM_FUNC) return NULL;
        // all funcs, incl. the specialized ones, are declared before any body is emitted
        ASSERT(sym->ir_val);
        return sym->ir_val;
    }

    ASSERT(callee->kind == KLR_VALUE_EXT_FUNC);
    char *path = ((KlrExtFunc *)callee)->module->name;
    Symbol *sym = find_ext_symbol(ps, path, mangled_name);
    if (!sym || sym->kind != SYM_FUNC) return NULL;
    KlrValue *fn = klr_add_ext_func(MOD, path, ((FuncSymbol *)sym)->ret, mangled_name);
    ((KlrExtFunc *)fn)->proto = sym->ts;
    return fn;
}

// 'ts' of the generic body with its type variables replaced by 'tp_args', the same as the
// signature of the specialized function (update_specialized_func()). A generic instance
// (list[T], Cell[T]) becomes the instance for the concrete args (list[int64], Cell[int64]), as
// in hand-written code: an instance is only a type for checking, generic classes and traits are
// not specialized, their methods stay the erased ones.
static TypeSpec *specialize_type_spec(TypeSpec *ts, Vector *tp_args, void *ctx)
{
    if (!ts) return NULL;
    ParserState *ps = ctx;
    return type_spec_specialize(ts, tp_args, ps->pm->stbl, ps->pm);
}

// The callee of a call to intf method 'intf' on a value of 'ts' in a specialized clone:
// - 'ts' is a trait instance (Sequence[int64]): the intf of that instance, the callee a call on a
//   value of it has in hand-written code;
// - 'ts' is a class: its method the call is devirtualized to, NULL if the class does not define
//   it (e.g. a default method of the trait).
static KlrValue *resolve_specialized_method(TypeSpec *ts, KlrValue *intf, void *ctx)
{
    ParserState *ps = ctx;
    Symbol *sym = get_symbol_by_id(ts->sym_id);
    if (!sym) return NULL;

    if (sym->kind == SYM_INSTANCE && ((InstanceSymbol *)sym)->origin->kind == SYM_TRAIT) {
        Symbol *meth = get_instance_method((InstanceSymbol *)sym, intf->name, ps);
        return meth ? get_callable(ps, meth) : NULL;
    }

    if (sym->kind == SYM_INSTANCE) sym = ((InstanceSymbol *)sym)->origin;
    if (sym->kind != SYM_CLASS) return NULL;

    KlassSymbol *kls_sym = (KlassSymbol *)sym;
    Symbol *meth = stbl_get(kls_sym->stbl, intf->name);
    if (!meth || meth->kind != SYM_FUNC) return NULL;
    if (meth->ir_val) return meth->ir_val;

    // a method of an external class, the same as calling it on a value of the class
    ASSERT(meth->flags & SYM_FLAGS_EXT);
    if (!kls_sym->ir_val) {
        Symbol *parent = kls_sym->parent;
        ASSERT(parent && parent->kind == SYM_PACKAGE);
        kls_sym->ir_val = klr_add_ext_klass(MOD, parent->name, kls_sym->instance_ts, sym->name);
    }
    FuncSymbol *fn_sym = (FuncSymbol *)meth;
    KlrValue *val = klr_add_ext_method((KlrExtKlass *)kls_sym->ir_val, fn_sym->ret, meth->name);
    ((KlrExtFunc *)val)->proto = fn_sym->ts;
    meth->ir_val = val;
    return val;
}

// the intf index of trait 'trait_ts' for a make_intf of a value of class 'ts', -1 if a 'ts'
// value needs no make_intf to be a 'trait_ts' value
static int specialized_intf_index(TypeSpec *ts, TypeSpec *trait_ts, void *ctx)
{
    if (!_intf_upcast_needed(ts, trait_ts)) return -1;

    Symbol *obj_sym = get_symbol_by_id(ts->sym_id);
    if (obj_sym->kind == SYM_INSTANCE) obj_sym = ((InstanceSymbol *)obj_sym)->origin;
    if (obj_sym->kind != SYM_CLASS) return -1;

    // the type argument satisfies the bound, so the class implements the trait
    int intf_index = get_intf_index(obj_sym, intf_canonical_ts(trait_ts));
    ASSERT(intf_index >= 0);
    return intf_index;
}

// clone the generic bodies into the specialized functions declared by
// _declare_func_and_specialized()
static void emit_specialized_funcs(ParserState *ps)
{
    // resolve_specialized_call() looks up external symbols in the current scope, the top one as
    // when parsing
    ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
    scope->stbl = ps->pm->stbl;

    KlrSpecializeHooks hooks = {
        .specialize_ts = specialize_type_spec,
        .resolve_call = resolve_specialized_call,
        .resolve_method = resolve_specialized_method,
        .intf_index = specialized_intf_index,
        .ctx = ps,
    };

    Stmt *s;
    vector_foreach(s, &ps->stmts) {
        if (!s || s->kind != STMT_FUNC_KIND) continue;
        if (!has_specialized_meta(s)) continue;

        FuncDeclStmt *fn = (FuncDeclStmt *)s;
        KlrFunc *origin = (KlrFunc *)fn->sym->ir_val;

        Vector *tp_args;
        vector_foreach(tp_args, get_specialized_types_list(s)) {
            char *mangled_name = mangle_func_name(fn->id.name, tp_args);
            Symbol *spec_sym = stbl_get(ps->pm->stbl, mangled_name);
            ASSERT(spec_sym && spec_sym->ir_val);
            KlrFunc *new_fn = (KlrFunc *)spec_sym->ir_val;
            klr_specialize_func(origin, new_fn, tp_args, &hooks);
            new_fn->no_inline = origin->no_inline;

            if (dump_no_opt_ir_enabled()) {
                fprintf(stdout, "--- IR Dump After ir-gen(no-opt) ---\n");
                klr_print_func(new_fn, stdout);
            }
        }
    }

    exit_scope(ps);
}

// 'self' of a generic class is typed with its own type parameters, e.g. 'Foo[Foo:K]'.
static TypeSpec *_self_type_of(KlassSymbol *sym, ParserModule *pm)
{
    if (!sym || vector_empty(&sym->tps)) return NULL;
    Vector *args = vector_create_ptr();
    TypeParamSymbol *tp;
    vector_foreach(tp, &sym->tps) {
        TypeSpec *gv = generic_var_type_spec(tp->name, tp->index, tp->id, tp->owner->name);
        vector_push_back(args, &gv);
    }
    InstanceSymbol *inst = find_or_add_instance(pm->stbl, (Symbol *)sym, args, pm);
    vector_destroy(args);
    return inst ? inst->instance_ts : NULL;
}

static void _add_method(KlrKlass *kls, FuncDeclStmt *meth, TypeSpec *self_ts)
{
    Ident *id = &meth->id;
    FuncSymbol *_sym = (FuncSymbol *)meth->sym;

    KlrValue *fval = klr_add_method(kls, _sym->ret, id->name);

    if (!(_sym->flags & SYM_FLAGS_STATIC)) {
        ((KlrFunc *)fval)->self = klr_func_add_param(fval, self_ts ? self_ts : kls->ts, "self");
    }

    KlrValue *param;
    ArgInfo *arg;
    vector_foreach(arg, _sym->params) {
        param = klr_func_add_param(fval, arg->ts, arg->name);
        arg->sym->ir_val = param;
    }

    _sym->ir_val = fval;
}

static void _add_klass(KlrModule *m, KlassDeclStmt *kls, ParserModule *pm)
{
    Ident *id = &kls->id;
    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    KlrValue *kval = klr_add_klass(m, sym->instance_ts, id->name);
    TypeSpec *self_ts = _self_type_of(sym, pm);

    Stmt *s;
    vector_foreach(s, kls->stmts) {
        if (!s) continue;
        if (s->kind == STMT_VAR_KIND) {
            VarDeclStmt *var = (VarDeclStmt *)s;
            Symbol *_sym = var->sym;
            ASSERT(_sym->kind == SYM_VAR);
            _sym->ir_val = klr_add_field(kval, _sym->name, _sym->ts);
        } else if (s->kind == STMT_FUNC_KIND) {
            FuncDeclStmt *fn = (FuncDeclStmt *)s;
            _add_method((KlrKlass *)kval, fn, self_ts);
        } else {
            UNREACHABLE();
        }
    }

    sym->ir_val = kval;
}

static void _add_intf(KlrTrait *trait, FuncSymbol *sym)
{
    KlrValue *fval = klr_add_intf(trait, sym->ret, sym->name);
    sym->ir_val = fval;
}

static void _add_inherited_intf(KlrTrait *trait, InheritedFunc *sym)
{
    FuncSymbol *origin = sym->origin;
    KlrValue *fval = klr_add_intf(trait, origin->ret, origin->name);
    sym->ir_val = fval;
}

static void _add_trait(KlrModule *m, KlassDeclStmt *kls)
{
    Ident *id = &kls->id;
    KlassSymbol *sym = (KlassSymbol *)kls->sym;
    KlrValue *kval = klr_add_trait(m, sym->instance_ts, id->name);

    Symbol *s;
    vector_foreach(s, sym->funcs) {
        if (!s) continue;
        if (s->kind == SYM_FUNC) {
            _add_intf((KlrTrait *)kval, (FuncSymbol *)s);
        } else if (s->kind == SYM_INHERITED) {
            InheritedFunc *inherited = (InheritedFunc *)s;
            _add_inherited_intf((KlrTrait *)kval, inherited);
        } else {
            UNREACHABLE();
        }
    }

    sym->ir_val = kval;
}

void kl_gen_ir(ParserModule *pm)
{
    gen_pm = pm;
    KlrModule *m = klr_create_module(pm->path);
    pm->m = m;

    // add __init__ function firstly
    KlrValue *fn = klr_add_func(m, no_type_spec(), NULL, "__init__");
    klr_append_block(fn, "entry");
    m->init = (KlrFunc *)fn;

    int num_globals = 0;

    ParserState *ps;
    vector_foreach(ps, &pm->pss) {
        // visit all global variables and add them to ir module
        Stmt *s;
        vector_foreach(s, &ps->stmts) {
            if (!s) continue;
            if (s->kind == STMT_VAR_KIND) {
                VarDeclStmt *var = (VarDeclStmt *)s;
                if (var->which == VAR_DECL_CONST) continue;
                _add_global(m, var);
            } else if (s->kind == STMT_FUNC_KIND) {
                FuncDeclStmt *fn = (FuncDeclStmt *)s;
                _declare_func_and_specialized(m, fn, pm);
            } else if (s->kind == STMT_CLASS_KIND) {
                KlassDeclStmt *kls = (KlassDeclStmt *)s;
                _add_klass(m, kls, pm);
            } else if (s->kind == STMT_TRAIT_KIND) {
                KlassDeclStmt *kls = (KlassDeclStmt *)s;
                _add_trait(m, kls);
            } else {
                // do nothing
            }
        }
    }

    // add const globals after the variables of every file: a variable's index must be below
    // num_globals, which counts the variables only
    vector_foreach(ps, &pm->pss) {
        Stmt *s;
        vector_foreach(s, &ps->const_globals) {
            if (!s) continue;
            ASSERT(s->kind == STMT_VAR_KIND);
            VarDeclStmt *var = (VarDeclStmt *)s;
            ASSERT(var->which == VAR_DECL_CONST);
            _add_global(m, var);
        }
    }

    // the block where control currently ends; the last created block is not it when a
    // statement (e.g. a nested loop) adds blocks that come after its exit block
    KlrBasicBlock *cur_bb = last_basic_block((KlrFunc *)fn);

    vector_foreach(ps, &pm->pss) {
        ParserScope *scope = enter_scope(ps, SCOPE_TOP, 0, "top");
        scope->bb = cur_bb;
        // emit ir for all statements
        Stmt *s;
        vector_foreach(s, &ps->stmts) {
            if (!s) continue;
            if (s->kind == STMT_VAR_KIND) {
                VarDeclStmt *var = (VarDeclStmt *)s;
                if (var->which == VAR_DECL_CONST) {
                    // Skip const global variables during normal parsing.
                    continue;
                }
                ++num_globals;
            }
            emit_ir_stmt(ps, s);
        }

        // emit ir for const global variables
        vector_foreach(s, &ps->const_globals) {
            if (!s) continue;
            emit_ir_stmt(ps, s);
        }

        // emit ir for static methods
        vector_foreach(s, &ps->static_methods) {
            if (!s) continue;
            emit_ir_stmt(ps, s);
        }

        cur_bb = scope->bb;
        exit_scope(ps);
    }

    m->num_globals = num_globals;

    // all generic bodies are emitted, clone them into the specialized functions
    vector_foreach(ps, &pm->pss) {
        emit_specialized_funcs(ps);
    }

    if (dump_no_opt_ir_enabled()) {
        fprintf(stdout, "--- IR Dump After ir-gen(no-opt) ---\n");
        klr_print_func((KlrFunc *)fn, stdout);
    }

    if (klr_func_empty((KlrFunc *)fn)) {
        klr_delete_func(m, (KlrFunc *)fn);
        m->init = NULL;
    } else {
        /*
        Terminate the block where control ends. The post-RPO add in _do_lsra() (lsra.c) is
        a further fixup for the layout-last block.
        */
        klr_add_last_return(cur_bb);

        // add symbol table entry for __init__ function
        HashMap *stbl = pm->stbl;
        Symbol *sym = stbl_add_func(stbl, "__init__", no_type_spec(), NULL, 0);
        sym->ir_val = (KlrValue *)m->init;
    }

    gen_pm = NULL;
}

#ifdef __cplusplus
}
#endif
