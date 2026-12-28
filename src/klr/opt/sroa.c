/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Scalar replacement of non-escaping objects, first conservative cut:
 *   - the object is allocated by OP_NEW and judged KLR_ESC_NONE by kl_escape_pass;
 *   - the fresh object flows into exactly one immutable local slot (one move), and may be
 *     the self argument of one call to a trivial __init__ of its own class (a body that only
 *     stores constant defaults into scalar fields and returns void);
 *   - the slot is only read / written through OP_GET_FIELD / OP_SET_FIELD with a constant
 *     field of scalar type (int / float / bool).
 * Each accessed field becomes a mutable local slot zero-initialized at the allocation site,
 * so a read before any write keeps the zero value the heap object would have had. Fields
 * never accessed vanish with the object: it never escapes and its identity is never used.
 *
 * Tuples (OP_BUILD_TUPLE) get the same treatment, read-only: the slot may only be read
 * through OP_SEQ_GET with a constant in-range index of scalar element type. Every accessed
 * element gets an immutable snapshot slot captured at the build site, since a mutable
 * element local may be reassigned after the build and the tuple keeps the construction
 * value. Constant tuples (klr_const_tuple) are shared const-pool objects, not allocation
 * sites; their constant-index reads fold in const-copy-prop instead.
 *
 * A rewritten function is cleaned up with const-copy-prop and DCE right here: SROA
 * exposes fresh constants and single-use copies, and no consumer may be left with two
 * constant operands (isel asserts such binaries came from the inliner), even on paths
 * without a later optimize run.
 */

#include "sroa.h"
#include <string.h>
#include "atom.h"
#include "cmd.h"
#include "escape.h"
#include "mm.h"
#include "opt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _SroaSite {
    KlrInsn *alloc;
    /* OP_BUILD_TUPLE instead of OP_NEW: read-only elements, no class and no ctor */
    int is_tuple;
    KlrKlass *klass;
    /* the immutable local slot the object moves into */
    KlrValue *slot;
    KlrInsn *slot_move;
    /* the call to the trivial __init__, if any, and its body */
    KlrInsn *init_call;
    KlrFunc *init_fn;
} SroaSite;

static int scalar_field(TypeSpec *ts)
{
    if (!ts) return 0;

    switch (ts->kind) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BOOL:
            return 1;
        default:
            return 0;
    }
}

/* the zero value a fresh heap object holds in this field */
static KlrValue *field_zero(KlrField *field, KlrModule *m)
{
    TypeSpec *ts = field->ts;

    switch (ts->kind) {
        case TYPE_INT:
            return klr_const_int(0, ts, m);
        case TYPE_FLOAT:
            return klr_const_float(0.0, ts, m);
        default:
            return klr_const_bool(0, m);
    }
}

/*
 * a constructor we can fold into the allocation site: one block whose body only stores
 * constant defaults into scalar fields of self and returns void (or is empty). Anything
 * else (branches, calls, non-constant or non-scalar stores) keeps the object on the heap.
 */
static int simple_init(KlrFunc *fn)
{
    if (fn->no_inline) return 0;

    KlrValue *self = vector_get(&fn->params, 0);
    if (!self) return 0;

    int nbb = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        nbb++;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (insn_is(insn, OP_RET_VOID)) continue;
            if (!insn_is(insn, OP_SET_FIELD)) return 0;
            if (insn_oper_value(insn, 0) != self) return 0;

            KlrValue *field = insn_oper_value(insn, 1);
            if (field->kind != KLR_VALUE_FIELD) return 0;
            if (!scalar_field(field->ts)) return 0;

            KlrValue *val = insn_oper_value(insn, 2);
            if (!klr_is_const(val)) return 0;
        }
    }

    if (nbb != 1) return 0;
    return 1;
}

/* the constant default the constructor stores into this field, NULL if it stores none */
static KlrValue *init_value(SroaSite *site, KlrField *field)
{
    if (!site->init_fn) return NULL;

    KlrBasicBlock *bb;
    basic_block_foreach(bb, site->init_fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!insn_is(insn, OP_SET_FIELD)) continue;
            KlrValue *f = insn_oper_value(insn, 1);
            if (f == (KlrValue *)field) return insn_oper_value(insn, 2);
        }
    }

    return NULL;
}

/* classify one use of the fresh object: the move into the slot, or the empty __init__ call */
static int check_alloc_use(SroaSite *site, KlrUse *use)
{
    KlrInsn *insn = use->insn;

    if (insn_is(insn, OP_MOVE) && use->oper == &insn->opers[1]) {
        if (site->slot_move) return 0;

        KlrValue *dst = insn_oper_value(insn, 0);
        if (!klr_is_local(dst)) return 0;
        if (!klr_is_immutable(dst) || dst->def_count != 1) return 0;

        site->slot_move = insn;
        site->slot = dst;
        return 1;
    }

    if (insn_is(insn, OP_IR_CALL)) {
        /* a tuple has no constructor; any call on it keeps it on the heap */
        if (site->is_tuple) return 0;
        if (site->init_call || insn->tp_args) return 0;
        if (insn->num_opers != 2) return 0;
        if (insn_oper_value(insn, 1) != (KlrValue *)site->alloc) return 0;

        KlrValue *callee = insn_oper_value(insn, 0);
        if (!callee || !klr_is_func(callee)) return 0;

        KlrFunc *fn = (KlrFunc *)callee;
        if (fn->klass != site->klass || !str_equal(fn->name, "__init__")) return 0;
        if (!simple_init(fn)) return 0;

        site->init_call = insn;
        site->init_fn = fn;
        return 1;
    }

    return 0;
}

/* the slot may only be the object of a constant scalar field read / write */
static int check_slot_use(KlrUse *use)
{
    KlrInsn *insn = use->insn;
    if (!insn_or(insn, OP_GET_FIELD, OP_SET_FIELD)) return 0;
    if (use->oper != &insn->opers[0]) return 0;

    KlrValue *field = insn_oper_value(insn, 1);
    if (field->kind != KLR_VALUE_FIELD) return 0;
    return scalar_field(field->ts);
}

/* the value of an int constant, same reading as the loop unroller uses */
static int const_int_value(KlrValue *val, int64_t *out)
{
    if (!klr_is_const(val)) return 0;
    KlrConst *kc = (KlrConst *)val;
    if (kc->which != CONST_INT) return 0;
    *out = (int64_t)kc->ival;
    return 1;
}

/* the tuple slot may only be read at a constant in-range index of scalar element type */
static int check_tuple_slot_use(KlrUse *use, KlrInsn *alloc)
{
    KlrInsn *insn = use->insn;
    if (!insn_is(insn, OP_SEQ_GET)) return 0;
    if (use->oper != &insn->opers[0]) return 0;

    int64_t idx;
    if (!const_int_value(insn_oper_value(insn, 1), &idx)) return 0;
    if (idx < 0 || idx >= alloc->num_opers) return 0;

    KlrValue *elem = insn_oper_value(alloc, (int)idx);
    return scalar_field(elem->ts);
}

static int find_site(KlrInsn *alloc, SroaSite *site)
{
    memset(site, 0, sizeof(*site));
    site->alloc = alloc;

    if (insn_is(alloc, OP_BUILD_TUPLE)) {
        /* the variadic form collects call slots, its opers are not plain elements */
        if (alloc->num_args > 0) return 0;
        site->is_tuple = 1;
    } else {
        KlrValue *klass = insn_oper_value(alloc, 0);
        if (klass->kind != KLR_VALUE_KLASS) return 0;
        site->klass = (KlrKlass *)klass;
    }

    KlrUse *use;
    use_foreach(use, alloc) {
        if (!check_alloc_use(site, use)) return 0;
    }
    if (!site->slot) return 0;

    use_foreach(use, site->slot) {
        if (site->is_tuple) {
            if (!check_tuple_slot_use(use, alloc)) return 0;
        } else {
            if (!check_slot_use(use)) return 0;
        }
    }

    return 1;
}

static void rewrite_site(SroaSite *site, KlrModule *m)
{
    KlrInsn *alloc = site->alloc;
    KlrValue *slot = site->slot;

    int nfields = vector_size(&site->klass->fields);
    KlrValue **slots = mm_alloc(sizeof(KlrValue *) * nfields);
    memset(slots, 0, sizeof(KlrValue *) * nfields);

    /* one zero-initialized slot per accessed field, created at the allocation site */
    KlrBuilder bldr;
    bldr.bb = alloc->bb;
    bldr.it = alloc->bb_link.prev;

    KlrUse *use, *next;
    use_foreach(use, slot) {
        KlrField *field = (KlrField *)insn_oper_value(use->insn, 1);
        if (slots[field->index]) continue;

        char *name = atom_concat(3, slot->name, ".", field->name);
        KlrValue *fs = klr_build_local_var(&bldr, field->ts, name);

        /* the constructor's constant default if it sets one, else the zero value */
        KlrValue *init = init_value(site, field);
        if (!init) {
            init = field_zero(field, m);
        }
        klr_build_move(&bldr, fs, init);
        slots[field->index] = fs;
    }

    /* field reads become reads of the field slot, field writes become moves into it */
    use_foreach_safe(use, next, slot) {
        KlrInsn *insn = use->insn;
        KlrField *field = (KlrField *)insn_oper_value(insn, 1);
        KlrValue *fs = slots[field->index];

        if (insn_is(insn, OP_GET_FIELD)) {
            replace_all_uses_with(fs, (KlrValue *)insn);
        } else {
            KlrValue *val = insn_oper_value(insn, 2);
            bldr.bb = insn->bb;
            bldr.it = insn->bb_link.prev;
            klr_build_move(&bldr, fs, val);
        }

        klr_erase_insn(insn);
    }

    /*
     * erase the plumbing: the move, the empty ctor call and the allocation. Erasing the
     * move drops the last def of the slot, and fini_use erases the slot local itself.
     */
    klr_erase_insn(site->slot_move);
    if (site->init_call) {
        klr_erase_insn(site->init_call);
    }
    klr_erase_insn(alloc);

    mm_free(slots);
}

static void rewrite_tuple_site(SroaSite *site)
{
    KlrInsn *alloc = site->alloc;
    KlrValue *slot = site->slot;

    int nelems = alloc->num_opers;
    KlrValue **snaps = mm_alloc(sizeof(KlrValue *) * nelems);
    memset(snaps, 0, sizeof(KlrValue *) * nelems);

    /*
     * one immutable snapshot per accessed element, captured at the build site. The
     * cleanup after the rewrite forwards a snapshot to its source whenever that is
     * safe (const-copy-prop never forwards a mutable local into a let).
     */
    KlrBuilder bldr;
    bldr.bb = alloc->bb;
    bldr.it = alloc->bb_link.prev;

    KlrUse *use, *next;
    use_foreach_safe(use, next, slot) {
        KlrInsn *insn = use->insn;

        int64_t idx;
        const_int_value(insn_oper_value(insn, 1), &idx);

        if (!snaps[idx]) {
            KlrValue *elem = insn_oper_value(alloc, (int)idx);

            char buf[16];
            snprintf(buf, sizeof(buf), "%d", (int)idx);
            char *name = atom_concat(3, slot->name, ".", buf);

            KlrValue *snap = klr_build_local(&bldr, elem->ts, name);
            klr_build_move(&bldr, snap, elem);
            snaps[idx] = snap;
        }

        replace_all_uses_with(snaps[idx], (KlrValue *)insn);
        klr_erase_insn(insn);
    }

    /* erasing the move drops the last def of the slot, fini_use erases the slot local */
    klr_erase_insn(site->slot_move);
    klr_erase_insn(alloc);

    mm_free(snaps);
}

static int sroa_func(KlrFunc *fn, KlrModule *m)
{
    /* collect first: a rewrite erases insns that may sit anywhere in the function */
    Vector allocs;
    vector_init_ptr(&allocs);

    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!insn_or(insn, OP_NEW, OP_BUILD_TUPLE)) continue;
            if (insn->escape != KLR_ESC_NONE) continue;
            vector_push_back(&allocs, &insn);
        }
    }

    int changed = 0;
    for (int i = 0; i < vector_size(&allocs); i++) {
        KlrInsn *alloc = VECTOR_ITEMS(&allocs, KlrInsn *)[i];
        SroaSite site;
        if (!find_site(alloc, &site)) continue;

        if (site.is_tuple) {
            rewrite_tuple_site(&site);
        } else {
            rewrite_site(&site, m);
        }
        changed = 1;
    }

    vector_fini(&allocs);

    if (changed) {
        /* fold and clean what the rewrite exposed, see the file header */
        klr_const_copy_prop_pass(fn, NULL);
        klr_dce_pass(fn, NULL);
    }

    if (changed && dump_sroa_ir_enabled()) {
        if (fn->klass) {
            fprintf(stdout, "\n--- IR Dump After sroa [@%s::%s] ---\n", fn->klass->name, fn->name);
        } else {
            fprintf(stdout, "\n--- IR Dump After sroa [@%s] ---\n", fn->name);
        }
        klr_print_func(fn, stdout);
    }

    return changed;
}

int kl_sroa_pass(KlrModule *m)
{
    if (!m || m->errors > 0) return 0;
    if (!escape_enabled()) return 0;

    /* the debugger reads the objects of the frame, so they have to stay on the heap */
    if (debug_info_enabled()) return 0;

    int changed = 0;

    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        changed |= sroa_func(fn, m);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        func_foreach(fn, kls) {
            changed |= sroa_func(fn, m);
        }
    }

    return changed;
}

#ifdef __cplusplus
}
#endif
