/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "cgen.h"
#include "cmd.h"
#include "escape.h"
#include "klc.h"
#include "parser.h"

#ifdef __cplusplus
extern "C" {
#endif

static uint16_t klc_add_const(KlcFile *klc, Literal *lit)
{
    uint16_t index = 0;
    switch (lit->which) {
        case LIT_INT: {
            index = klc_add_int(klc, lit->ival, lit->sign, lit->len);
            break;
        }
        case LIT_FLT: {
            /* IEEE float literals (f16/f32/f64) */
            index = klc_add_float(klc, lit->fval, lit->len);
            break;
        }
        case LIT_BFLT16: {
            /* bf16 has its own klc const type: same width as f16, other tag */
            index = klc_add_bfp16(klc, lit->fval);
            break;
        }
        case LIT_STR: {
            index = klc_add_utf8(klc, lit->sval, lit->len);
            break;
        }
        case LIT_BYTES: {
            index = klc_add_bytes(klc, lit->sval, lit->len);
            break;
        }
        case LIT_BOOL: {
            index = klc_add_int(klc, lit->bval ? 1 : 0, 0, 1);
            break;
        }
        case LIT_NONE: {
            index = klc_add_none(klc);
            break;
        }
        default: {
            UNREACHABLE();
        }
    }
    return index;
}

static void write_meta_type(TypeSpec *ts, Vector *vec, KlcFile *klc)
{
    int len = strlen(ts->signature);
    uint16_t index = klc_add_str(klc, ts->signature, len);
    vector_push_back(vec, &index);
}

static void write_meta_global(VarSymbol *var, KlcFile *klc)
{
    if (var->flags & SYM_FLAGS_CONST && !(var->flags & SYM_FLAGS_PUBLIC)) {
        // constant and not public, skip writing metadata for it
        log_info("Skipping constant and not public variable: %s\n", var->name);
        return;
    }

    int flags = 0;

    if (var->flags & SYM_FLAGS_MUTABLE) {
        flags |= KLC_FLAGS_MUT;
    }

    if (var->flags & SYM_FLAGS_CONST) {
        flags |= KLC_FLAGS_CONST;
    }

    if (var->flags & SYM_FLAGS_PUBLIC) {
        flags |= KLC_FLAGS_PUB;
    }

    uint16_t dfl_val_idx = 0;
    Literal *lit = var->lit;
    if (lit) {
        dfl_val_idx = klc_add_const(klc, lit);
    }

    klc_add_var(klc, var->name, var->ts->signature, dfl_val_idx, flags);
}

/*
 * The escape summary to serialize for a function: the hand-written '@noesc'
 * contract names plus every reference parameter the escape analysis proved
 * KLR_ESC_NONE. The verdict is a property of the function body (caller
 * independent), so it is exported for any function with an analyzed body,
 * including the implicit 'self' of an instance method. The two-level verdict
 * (NONE/GLOBAL) is fully encoded by the NONE set: an unlisted reference
 * parameter falls back to the reader's conservative GLOBAL default, and a
 * scalar is NONE by its type. An opaque function has no analyzed body, so only
 * its hand-written contract is exported.
 */
static Vector *collect_noesc_names(FuncSymbol *fn_sym)
{
    Vector *names = vector_create_ptr();

    /* the hand-written '@noesc' contract first, so its names keep their order */
    if (fn_sym->noesc_params) {
        char *name;
        vector_foreach(name, fn_sym->noesc_params) {
            vector_push_back(names, &name);
        }
    }

    /* then the inferred no-escape reference parameters of the analyzed body */
    KlrValue *ir = fn_sym->ir_val;
    if (ir && klr_is_func(ir)) {
        KlrFunc *fn = (KlrFunc *)ir;
        KlrParam *param;
        vector_foreach(param, &fn->params) {
            KlrValue *pv = (KlrValue *)param;
            if (param->escape != KLR_ESC_NONE) continue;
            if (!klr_type_may_ref(pv->ts)) continue;
            if (!pv->name || !pv->name[0]) continue;

            int found = 0;
            char *n;
            vector_foreach(n, names) {
                if (str_equal(n, pv->name)) {
                    found = 1;
                    break;
                }
            }
            if (!found) vector_push_back(names, &pv->name);
        }
    }

    return names;
}

static void write_meta_func(FuncSymbol *fn_sym, KlcKlass *klass, KlcFile *klc)
{
    int flags = 0;

    if (fn_sym->flags & SYM_FLAGS_PUBLIC) {
        flags |= KLC_FLAGS_PUB;
    }

    if (fn_sym->flags & SYM_FLAGS_STATIC) {
        flags |= KLC_FLAGS_STATIC;
    }

    KlcFunc *fn = NULL;
    if (klass) {
        flags |= KLC_FLAGS_METH;
        fn = klc_klass_add_func(klass, fn_sym->name, fn_sym->ret->signature, flags);
    } else {
        fn = klc_add_func(klc, fn_sym->name, fn_sym->ret->signature, flags);
    }

    fn->code_index = fn_sym->code_index;

    // add type parameters
    TypeParamSymbol *tp;
    vector_foreach(tp, &fn_sym->tps) {
        if (!tp) continue;

        KlcTypeParam *klc_tp = klc_func_add_tp(fn, tp->name);
        klc_tp->which = (int8_t)tp->which;
        if (tp->dfl_ts) {
            int dfl_len = strlen(tp->dfl_ts->signature);
            klc_tp->dfl_index = klc_add_str(klc, tp->dfl_ts->signature, dfl_len);
        }

        TypeSpec *_ts;
        vector_foreach(_ts, &tp->bound) {
            if (!_ts) continue;
            write_meta_type(_ts, &klc_tp->bounds, klc);
        }
    }

    // add argument info
    ArgInfo *item;
    vector_foreach(item, fn_sym->params) {
        if (!item) continue;
        uint16_t dfl_val_idx = 0;
        if (item->sym) {
            /* Parsed function (parse_func_meta): the param owns a real VarSymbol
               and its ->lit holds the default value. */
            ASSERT(item->sym->kind == SYM_VAR);
            VarSymbol *var_sym = (VarSymbol *)item->sym;
            ASSERT(var_sym->scope == VAR_SCOPE_PARAM);
            if (var_sym->lit) {
                // has default value
                dfl_val_idx = klc_add_const(klc, var_sym->lit);
            }
        } else if (item->has_dfl_val) {
            /* No param VarSymbol: this ArgInfo is metadata only, which happens for
               - a specialized clone (update_specialized_func): its body is IR-cloned
                 from the origin, so no param VarSymbol is ever created;
               - a function loaded from a .klc (load_func): only serialized metadata
                 is reconstructed, again without a VarSymbol.
               In both cases the default rides on ArgInfo.dfl_val, not item->sym->lit. */
            ASSERT(item->dfl_val);
            dfl_val_idx = klc_add_const(klc, item->dfl_val);
        }
        klc_func_add_arg(fn, item->name, item->ts->signature, dfl_val_idx);
    }

    // add annotations
    if (fn_sym->ann) {
        klc_func_add_ann(fn, fn_sym->ann, fn_sym->ann_key, fn_sym->ann_val);
        // add params for bench annotation
        if (fn_sym->ann_params) {
            KlcAnnot *ann = vector_get(&fn->anns, vector_size(&fn->anns) - 1);
            AnnotParam *param;
            vector_foreach(param, fn_sym->ann_params) {
                klc_func_add_ann_param(fn, ann, param->key, param->which, param->ival, param->sval);
            }
        }
    }

    /*
     * '@noesc' escape summary: the parameter names ride as bare-id annotation
     * params (which = ANNOT_PARAM_ID), so they survive the .klc round-trip and
     * load_func can rebuild noesc_params for the escape analysis. The list merges
     * the hand-written contract with the inferred no-escape parameters (see
     * collect_noesc_names), so a koala wrapper like 'print' carries its summary
     * too. This reuses write_anns: no new field and no .klc format change.
     */
    Vector *noesc_names = collect_noesc_names(fn_sym);
    if (!vector_empty(noesc_names)) {
        klc_func_add_ann(fn, "noesc", NULL, NULL);
        KlcAnnot *ann = vector_get(&fn->anns, vector_size(&fn->anns) - 1);
        char *name;
        vector_foreach(name, noesc_names) {
            klc_func_add_ann_param(fn, ann, name, ANNOT_PARAM_ID, 0, NULL);
        }
    }
    vector_destroy(noesc_names);
}

static void write_meta_field(VarSymbol *fld_sym, KlcKlass *klass)
{
    int flags = 0;
    if (fld_sym->flags & SYM_FLAGS_MUTABLE) {
        flags |= KLC_FLAGS_MUT;
    }

    if (fld_sym->flags & SYM_FLAGS_PUBLIC) {
        flags |= KLC_FLAGS_PUB;
    }

    klc_klass_add_field(klass, fld_sym->name, fld_sym->ts->signature, flags);
}

static void write_meta_enum(EnumSymbol *enum_sym, KlcFile *klc)
{
    if (!(enum_sym->flags & SYM_FLAGS_PUBLIC)) return;

    KlcEnum *enm = klc_add_enum(klc, enum_sym->name);
    EnumMemberSym *member;
    vector_foreach_ptr(member, &enum_sym->members) {
        uint16_t name_index = klc_add_str(klc, member->name, strlen(member->name));
        klc_enum_add_value(enm, name_index, member->val);
    }
}

static void write_meta_intf_entry(IntfEntry *intf_entry, KlcKlass *klass)
{
    Symbol *trait_sym = intf_entry->trait;
    ASSERT(trait_sym->kind == SYM_TRAIT);
    uint16_t index = klc_add_str(klass->filp, trait_sym->name, strlen(trait_sym->name));
    KlcIntfEntry *entry = klc_klass_add_intf_entry(klass);
    entry->name_index = index;

    FuncSymbol *fn_sym;
    vector_foreach(fn_sym, &intf_entry->methods) {
        ASSERT(fn_sym);
        if (fn_sym->kind == SYM_INHERITED) {
            fn_sym = ((InheritedFunc *)fn_sym)->origin;
        }
        ASSERT(fn_sym->kind == SYM_FUNC);
        if (fn_sym->code_index == -1) {
            uint16_t name_index = klc_add_rt_str(klass->filp, fn_sym->name, strlen(fn_sym->name));
            ASSERT(name_index < 0x8000u);
            name_index += 0x8000u;
            vector_push_back(&entry->methods, &name_index);
        } else {
            vector_push_back(&entry->methods, (uint16_t *)&fn_sym->code_index);
        }
    }

    IntfEntry *parent;
    vector_foreach(parent, &intf_entry->parents) {
        if (!parent) continue;
        vector_push_back(&entry->parents, (uint16_t *)&parent->index);
    }
}

static void write_meta_klass(KlassSymbol *kls_sym, KlcFile *klc)
{
    int flags = 0;
    if (kls_sym->flags & SYM_FLAGS_PUBLIC) {
        flags |= KLC_FLAGS_PUB;
    }

    if (kls_sym->kind == SYM_TRAIT) {
        flags |= KLC_FLAGS_TRAIT;
    }

    KlcKlass *klass = klc_add_klass(klc, kls_sym->name, flags);
    kls_sym->klc_entry = klass;

    // add type parameters
    TypeParamSymbol *tp;
    vector_foreach(tp, &kls_sym->tps) {
        if (!tp) continue;

        KlcTypeParam *klc_tp = klc_klass_add_tp(klass, tp->name);
        klc_tp->which = (int8_t)tp->which;
        if (tp->dfl_ts) {
            int dfl_len = strlen(tp->dfl_ts->signature);
            klc_tp->dfl_index = klc_add_str(klc, tp->dfl_ts->signature, dfl_len);
        }
        TypeSpec *_ts;
        vector_foreach(_ts, &tp->bound) {
            if (!_ts) continue;
            write_meta_type(_ts, &klc_tp->bounds, klc);
        }
    }

    TypeSpec *ts;

    // add base classes
    vector_foreach(ts, &kls_sym->bases) {
        if (!ts) continue;
        write_meta_type(ts, &klass->bases, klc);
    }

    // add pip & lro
    vector_foreach(ts, &kls_sym->pip) {
        if (!ts) continue;
        write_meta_type(ts, &klass->pip, klc);
    }

    vector_foreach(ts, &kls_sym->lro) {
        if (!ts) continue;
        write_meta_type(ts, &klass->lro, klc);
    }

    // add fields
    VarSymbol *field;
    vector_foreach(field, kls_sym->fields) {
        if (!field) continue;
        write_meta_field(field, klass);
    }

    // add methods
    Symbol *fn;
    vector_foreach(fn, kls_sym->funcs) {
        if (!fn) continue;
        if (fn->kind != SYM_FUNC) continue;
        write_meta_func((FuncSymbol *)fn, klass, klc);
    }
}

static void write_meta(HashMap *stbl, KlcFile *klc)
{
    // write global variables, functions and classes&traits
    HashMapIter it;
    hashmap_iter_init(stbl, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        Symbol *sym = (Symbol *)hashmap_iter_entry(&it);
        switch (sym->kind) {
            case SYM_VAR: {
                VarSymbol *var = (VarSymbol *)sym;
                write_meta_global(var, klc);
                break;
            }

            case SYM_FUNC: {
                FuncSymbol *fn = (FuncSymbol *)sym;
                write_meta_func(fn, NULL, klc);
                break;
            }

            case SYM_CLASS:
            case SYM_TRAIT: {
                KlassSymbol *kls = (KlassSymbol *)sym;
                write_meta_klass(kls, klc);
                break;
            }

            case SYM_INSTANCE: {
                // do nothing
                break;
            }

            case SYM_INSTANCE_FUNC: {
                // do nothing
                break;
            }

            case SYM_ENUM: {
                write_meta_enum((EnumSymbol *)sym, klc);
                break;
            }

            case SYM_TYPE_ALIAS: {
                // do nothing
                break;
            }

            default: {
                UNREACHABLE();
                break;
            }
        }
    }

    if (dump_itable_enabled()) {
        // dump interface table for debugging
        dump_intf_table(stbl);
    }

    // write interface table for each class
    HashMapIter it2;
    hashmap_iter_init(stbl, &it2, 0, 1);
    while (hashmap_iter_next(&it2)) {
        Symbol *sym = (Symbol *)hashmap_iter_entry(&it2);
        if (sym->kind != SYM_CLASS) continue;
        // add interface table
        KlassSymbol *kls_sym = (KlassSymbol *)sym;
        IntfEntry *intf_entry;
        vector_foreach(intf_entry, &kls_sym->intf_table) {
            if (!intf_entry) continue;
            write_meta_intf_entry(intf_entry, kls_sym->klc_entry);
        }
    }
}

static uint16_t _write_rt_const(KlcFile *klc, KlMachConst *kc)
{
    /*
     * The machine const pool adds a container's elements before the container
     * itself, and write_rt_data() walks the pool in order. So a sub-const
     * shared by several containers is already written when we get here: reuse
     * its klc index instead of emitting it twice, which would shift all later
     * const indices and corrupt every loadk that references them.
     */
    int written = vector_size(klc->objs + ITEM_RT_CONST) - 1;
    if (kc->index < written) {
        return (uint16_t)(kc->index + 1);
    }

    switch (kc->tag) {
        case KL_MACH_CONST_NONE:
            return klc_add_rt_none(klc);
        case KL_MACH_CONST_INT:
            return klc_add_rt_int(klc, kc->i64, 1, kc->len);
        case KL_MACH_CONST_UINT:
            return klc_add_rt_int(klc, kc->u64, 0, kc->len);
        case KL_MACH_CONST_FLOAT:
            return klc_add_rt_float(klc, kc->f64, kc->len);
        case KL_MACH_CONST_BF16:
            return klc_add_rt_bfp16(klc, kc->f64);
        case KL_MACH_CONST_BOOL:
            return klc_add_rt_bool(klc, kc->bval);
        case KL_MACH_CONST_STR:
            return klc_add_rt_str(klc, kc->str, kc->len);
        case KL_MACH_CONST_BYTES:
            return klc_add_rt_bytes(klc, kc->str, kc->len);
        case KL_MACH_CONST_TUPLE: {
            Vector *list = vector_create(sizeof(uint16_t));
            Vector *vec = kc->list;
            KlMachConst *item;
            vector_foreach(item, vec) {
                if (!item) continue;
                uint16_t idx = _write_rt_const(klc, item);
                vector_push_back(list, &idx);
            }
            return klc_add_rt_tuple(klc, list);
        }
        case KL_MACH_CONST_RANGE: {
            Vector *list = vector_create(sizeof(uint16_t));
            Vector *vec = kc->list;
            KlMachConst *range_item;
            vector_foreach(range_item, vec) {
                if (!range_item) continue;
                uint16_t idx = _write_rt_const(klc, range_item);
                vector_push_back(list, &idx);
            }
            return klc_add_rt_range(klc, list);
        }
        case KL_MACH_CONST_SLICE: {
            Vector *list = vector_create(sizeof(uint16_t));
            Vector *vec = kc->list;
            KlMachConst *range_item;
            vector_foreach(range_item, vec) {
                if (!range_item) continue;
                uint16_t idx = _write_rt_const(klc, range_item);
                vector_push_back(list, &idx);
            }
            return klc_add_rt_slice(klc, list);
        }
        default:
            UNREACHABLE();
    }
}

static uint32_t add_inline_site(KlcFile *klc, KlrInlineSite *site)
{
    if (!site) return 0;
    if (site->klc_index) return site->klc_index;
    uint32_t parent = add_inline_site(klc, site->parent);
    char *filename = strip_lineinfo() ? NULL : site->filename;
    uint32_t line = filename ? site->loc.line : 0;
    site->klc_index = klc_add_inline_site(klc, site->func_name, filename, line, parent);
    return site->klc_index;
}

/* the inlined sites of the instructions, also with '--strip-lineinfo', for the traceback of the
   inlined frames */
static void write_inline_sites(KlMachModule *m, KlcFile *klc)
{
    KlMachLoc *loc;
    int inlined = 0;
    vector_foreach(loc, &m->locs) {
        if (loc && loc->inlined_at) inlined = 1;
    }
    if (!inlined) return;

    // a site for each lineinfo, the runtime finds it the same way
    vector_foreach(loc, &m->locs) {
        if (!loc) continue;
        if (loc->pc < 0) continue;
        klc_add_inline_pc(klc, loc->pc, add_inline_site(klc, loc->inlined_at));
    }
}

/*
 * Local names of the debug profile (-g): params and named locals keep
 * dedicated slots (simple RA), so the name -> slot mapping is stable
 * for the debugger
 */
static void write_local_names(KlcFile *klc, KlrFunc *fn, uint16_t code_index)
{
    /* --dump=locals prints exactly the entries written to the .klc, so the
     * dump shares the filters below (what you see is what is written) */
    int dump = dump_locals_enabled();
    if (dump) {
        printf("\n--- local names of @%s ---\n", fn->name);
    }

    /* val->name is the source name; klr_value_name adds a display prefix */
    KlrParam **param;
    vector_foreach_ptr(param, &fn->params) {
        KlrValue *val = (KlrValue *)(*param);
        if (val->vreg < 0) continue;
        char *name = val->name;
        if (!name || !name[0]) continue;
        klc_add_local_name(klc, code_index, name, (uint16_t)val->vreg);
        if (dump) {
            printf("  %s -> r%d\n", name, val->vreg);
        }
    }

    KlrBasicBlock *bb;
    KlrInsn *insn;
    basic_block_foreach(bb, fn) {
        insn_foreach(insn, bb) {
            if (insn->fixedslot) continue;
            if (!klr_is_local((KlrValue *)insn)) continue;
            if (insn->vreg < 0) continue;
            char *name = ((KlrValue *)insn)->name;
            if (!name || !name[0]) continue;
            klc_add_local_name(klc, code_index, name, (uint16_t)insn->vreg);
            if (dump) {
                printf("  %s -> r%d\n", name, insn->vreg);
            }
        }
    }
}

static void write_rt_data(KlMachModule *m, KlcFile *klc, HashMap *stbl)
{
    klc->num_rt_consts = vector_size(&m->const_pool);

    KlMachConst *c;
    vector_foreach(c, &m->const_pool) {
        _write_rt_const(klc, c);
    }

    KlMachImport *imp;
    vector_foreach(imp, &m->import_table) {
        klc_add_import(klc, imp->kind, imp->path, imp->klass, imp->name, imp->slot_index);
    }

    BUF(buf);

    KlrFunc *fn;
    KlMachFunc *mach;
    vector_foreach(mach, &m->funcs) {
        fn = mach->origin;

        RESET_BUF(buf);

        Symbol *sym;
        int flags_;

        if (fn->klass) {
            buf_write_str(&buf, fn->klass->name);
            buf_write_char(&buf, '$');
            buf_write_str(&buf, fn->name);

            Symbol *_sym = stbl_get(stbl, fn->klass->name);
            ASSERT(_sym && _sym->kind == SYM_CLASS);
            KlassSymbol *kls_sym = (KlassSymbol *)_sym;
            sym = stbl_get(kls_sym->stbl, fn->name);

            flags_ = KLC_FLAGS_METH;
        } else {
            buf_write_str(&buf, fn->name);

            sym = stbl_get(stbl, fn->name);

            flags_ = 0;
        }

        ASSERT(sym && sym->kind == SYM_FUNC);
        FuncSymbol *fn_sym = (FuncSymbol *)sym;

        if (fn_sym->flags & SYM_FLAGS_PUBLIC) {
            flags_ |= KLC_FLAGS_PUB;
        }

        if (fn_sym->flags & SYM_FLAGS_NATIVE) {
            flags_ |= KLC_FLAGS_NATIVE;
        }

        if (fn_sym->flags & SYM_FLAGS_NATIVE_BODY) {
            flags_ |= KLC_FLAGS_NATIVE_BODY;
        }

        if (fn_sym->flags & SYM_FLAGS_INTRINSIC) {
            flags_ |= KLC_FLAGS_INTRINSIC;
        }

        int index = klc_add_code(klc, BUF_STR(buf), flags_, fn->nlocals, fn->max_call_args,
                                 mach->start_pc, mach->total_insns);
        ASSERT(index >= 1);
        ASSERT(index - 1 == mach->index);
        fn_sym->code_index = index - 1;

        if (debug_info_enabled()) {
            write_local_names(klc, fn, index - 1);
        }
    }

    FINI_BUF(buf);

    klc_add_bytecodes(klc, m->codes.size, m->codes.data);

    if (!strip_lineinfo()) {
        KlMachLoc *loc;
        vector_foreach(loc, &m->locs) {
            if (!loc) continue;
            /* an orphan loc (insn removed after cgen, pc never assigned) would
             * break the pc-sorted order find_lineinfo binary-searches */
            if (loc->pc < 0) continue;
            klc_add_lineinfo(klc, loc->pc, loc->line, loc->col, loc->filename);
        }
    }

    write_inline_sites(m, klc);
}

void write_to_klc(ParserModule *pm)
{
    KlcFile klc;
    init_klc_file(&klc, pm->path, pm->pkg_path);

    if (pm->m && pm->m->mach) {
        write_rt_data(pm->m->mach, &klc, pm->stbl);
        char *link;
        vector_foreach(link, &pm->links) {
            klc_add_link(&klc, link);
        }
    }

    write_meta(pm->stbl, &klc);

    write_klc_file(&klc);

    fini_klc_file(&klc);
}

#ifdef __cplusplus
}
#endif
