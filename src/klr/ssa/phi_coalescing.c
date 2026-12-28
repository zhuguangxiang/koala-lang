/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "atom.h"
#include "domtree.h"
#include "log.h"
#include "mm.h"
#include "opt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _KlrCoalesceContext {
    /* the function being de-SSA'd */
    KlrFunc *fn;
    /* dominator tree of the SSA CFG, used to order definitions for interference */
    KlrDomTree domtree;
    /* Tracker of all allocated KlrCongruenceValue nodes */
    Vector values;
    /* Global member directory: Value* -> Member* */
    HashMap member_map;
    /* all unique, final converged KlrCongruenceClass */
    Vector final_classes;
} KlrCoalesceContext;

// Congruence Value
// Binds a raw SSA value into a congruence class; interference is decided on the
// CFG (dominance + liveness), not on linear coordinates, see _values_interfere.
typedef struct _KlrCongruenceValue {
    /* The raw SSA variable pointer */
    KlrValue *val;
} KlrCongruenceValue;

// Congruence Class
// Represents a set of congruent SSA values
typedef struct _KlrCongruenceClass {
    /* representative leader of this class */
    KlrCongruenceValue *repr;
    /* containing pointers to KlrCongruenceMember */
    Vector members;
    /* the local carrying this class once the PHIs are eliminated, declared in the
       entry block; NULL for a trivial singleton class, which needs none */
    KlrValue *lc;
} KlrCongruenceClass;

// Congruence Member
// Flattened member entity mapping a single value back to its owner class
typedef struct _KlrCongruenceMember {
    HashMapEntry hnode;
    KlrCongruenceValue *key; // SSA Value
    KlrCongruenceClass *cls; // Congruence class
} KlrCongruenceMember;

/* One PHI operand that has to be copied along a CFG edge */
typedef struct _PhiCopy {
    /* the class of the PHI */
    struct _KlrCongruenceClass *cls;
    /* the local of the PHI's class */
    KlrValue *dst;
    /* the SSA value flowing in, renamed to its class local by PHASE B */
    KlrValue *src;
    /* the local `src` lives in at the end of the edge, NULL if it lives in no local */
    KlrValue *loc;
} PhiCopy;

/* A function/class symbol behaves like a constant here: no definition point in
 * this function, never stored at a definition, always copied on the edge it
 * arrives by (isel lowers the copy to load_func / load_type). */
static inline int _is_const_like(KlrValue *val)
{
    return klr_is_const(val) || klr_is_sym_const(val);
}

/* --- Interference, decided on the CFG (gh-161) --- */

/* _value_live_in is defined with the copy placement helpers below */
static bool _value_live_in(KlrFunc *fn, KlrValue *val, KlrBasicBlock *bb);

/* Block a value is defined in; a parameter is defined in the entry block */
static KlrBasicBlock *_def_block(KlrCoalesceContext *ctx, KlrValue *val)
{
    if (klr_is_insn(val)) return ((KlrInsn *)val)->bb;
    return ctx->fn->sbb;
}

/*
 * Is the definition of `ix` later than that of `iy` inside one block?
 * A parameter (NULL) comes first, then the PHIs (all at the block head),
 * then the normal instructions in order.
 */
static bool _def_later(KlrBasicBlock *bb, KlrInsn *ix, KlrInsn *iy)
{
    if (!ix) return false;
    if (!iy) return true;

    bool xphi = ix->code == OP_IR_PHI;
    bool yphi = iy->code == OP_IR_PHI;
    if (xphi || yphi) return yphi && !xphi;

    KlrInsn *insn;
    insn_foreach(insn, bb) {
        if (insn == ix) return false;
        if (insn == iy) return true;
    }
    return false;
}

/*
 * Does `val` have a normal use in `bb` strictly after instruction `after`?
 * `after == NULL` means after the block head, so every normal use counts.
 * PHI operands are read on the incoming edges, not inside the block.
 */
static bool _used_after(KlrBasicBlock *bb, KlrValue *val, KlrInsn *after)
{
    bool seen = false;
    if (!after) seen = true;

    KlrInsn *insn;
    insn_foreach(insn, bb) {
        if (insn == after) {
            seen = true;
            continue;
        }
        if (!seen) continue;
        if (insn->code == OP_IR_PHI) continue;

        for (int i = 0; i < insn->num_opers; i++) {
            if (insn_oper_value(insn, i) == val) return true;
        }
    }
    return false;
}

/*
 * Is `val` live at the end of `bb`? Either a PHI reads it on an edge leaving
 * `bb`, or it is live into some successor.
 */
static bool _value_live_out(KlrCoalesceContext *ctx, KlrValue *val, KlrBasicBlock *bb)
{
    if (_is_const_like(val)) return false;

    KlrUse *use;
    use_foreach(use, val) {
        KlrInsn *insn = use->insn;
        if (insn->code != OP_IR_PHI) continue;
        int index = use->oper - insn->opers;
        if (index >= insn->filled) continue;
        if (insn->phi_preds[index] == bb) return true;
    }

    KlrBasicBlock *succ;
    bb_succ_foreach(succ, bb) {
        if (_value_live_in(ctx->fn, val, succ)) return true;
    }
    return false;
}

/*
 * A constant has no definition; it is materialized by a copy on each incoming
 * edge where it feeds a PHI. It interferes with `v` when `v` is still live at
 * the end of any such predecessor, where that copy would overwrite it. This is
 * the CFG-correct form of the issue-94 fix (two loop accumulators both fed by 0).
 */
static bool _const_interferes(KlrCoalesceContext *ctx, KlrValue *c, KlrValue *v)
{
    if (_is_const_like(v)) return false;

    KlrUse *use;
    use_foreach(use, c) {
        KlrInsn *insn = use->insn;
        if (insn->code != OP_IR_PHI) continue;
        int index = use->oper - insn->opers;
        if (index >= insn->filled) continue;
        if (_value_live_out(ctx, v, insn->phi_preds[index])) return true;
    }
    return false;
}

/*
 * A 'T?' value and a 'T' value may share one class local (a single TValue
 * holds both), but a use must keep reading a value whose declared type
 * matches what the use expects: isel lowers 'cmpne v, nil' by that type,
 * and an unwrapped 'T' local would turn the nil check into a plain int
 * compare that never sees nil (gh-163). Such uses keep the original SSA
 * value, whose register is live there anyway, so no extra move is needed.
 */
static bool _optional_mismatch(TypeSpec *a, TypeSpec *b)
{
    if (!a || !b) return false;
    if (type_is_optional(a) == type_is_optional(b)) return false;
    return true;
}

/*
 * Does the PHI `val` keep a use that reads it inside a block? A PHI operand is an
 * edge binding and disappears with the PHIs, so such a use is not a real reader.
 */
static bool _phi_used_normally(KlrValue *val)
{
    KlrUse *use;
    use_foreach(use, val) {
        if (use->insn->code != OP_IR_PHI) return true;
    }
    return false;
}

/*
 * A PHI has no register of its own, so PHASE B can only rename its uses onto the class
 * local, and isel lowers a use by the declared type of the value it reads. Renaming a
 * 'T?' PHI onto a 'T' local therefore turns its nil check into a plain compare, which
 * reports nil and nil as unequal and takes the wrong branch (gh-163, gh-167). So two
 * classes may not merge when the merged local would drop the optional of a PHI that is
 * still read inside a block. The test is symmetric: renaming a 'T' PHI onto a 'T?'
 * local would retype its arithmetic uses just the same (gh-163). A PHI read only by
 * PHI operands is safe to rename: those are edge bindings and vanish together with
 * the PHIs.
 */
static bool _phi_optional_clash(KlrCongruenceClass *cls_dst, KlrCongruenceClass *cls_src)
{
    TypeSpec *lts = cls_dst->repr->val->ts;
    KlrCongruenceClass *classes[2] = { cls_dst, cls_src };

    for (int i = 0; i < 2; i++) {
        KlrCongruenceMember *member;
        vector_foreach(member, &classes[i]->members) {
            KlrValue *val = member->key->val;
            if (!klr_is_phi(val)) continue;
            if (!_optional_mismatch(val->ts, lts)) continue;
            if (_phi_used_normally(val)) return true;
        }
    }
    return false;
}

/*
 * Do two SSA values interfere (cannot share one local)? On SSA, two values can
 * only be live together if one is still live at the other's definition, and that
 * one's definition dominates the other's (Boissinot et al.). So order the two
 * definitions by dominance, then ask whether the earlier value is live at the
 * later definition; definitions that do not dominate each other never interfere.
 * This replaces the old linear-interval test, which ignored the CFG and missed
 * values kept live across a back edge (gh-161).
 */
static bool _values_interfere(KlrCoalesceContext *ctx, KlrValue *x, KlrValue *y)
{
    if (x == y) return false;
    if (_is_const_like(x)) return _const_interferes(ctx, x, y);
    if (_is_const_like(y)) return _const_interferes(ctx, y, x);

    KlrFunc *fn = ctx->fn;
    KlrBasicBlock *bx = _def_block(ctx, x);
    KlrBasicBlock *by = _def_block(ctx, y);
    KlrInsn *ix = NULL;
    KlrInsn *iy = NULL;
    if (klr_is_insn(x)) ix = (KlrInsn *)x;
    if (klr_is_insn(y)) iy = (KlrInsn *)y;

    if (bx == by) {
        /* two PHIs of one block are born together and both live on: they interfere */
        if (ix && iy && ix->code == OP_IR_PHI && iy->code == OP_IR_PHI) return true;

        /* put the earlier definition in a, the later in b */
        KlrValue *a = x;
        KlrInsn *ib = iy;
        bool b_phi = false;
        if (iy && iy->code == OP_IR_PHI) b_phi = true;
        if (_def_later(bx, ix, iy)) {
            a = y;
            ib = ix;
            b_phi = false;
            if (ix && ix->code == OP_IR_PHI) b_phi = true;
        }

        if (_value_live_out(ctx, a, bx)) return true;
        KlrInsn *after = ib;
        if (b_phi) after = NULL;
        return _used_after(bx, a, after);
    }

    if (klr_dominates(&ctx->domtree, bx, by)) {
        if (!_value_live_in(fn, x, by)) return false;
        if (_value_live_out(ctx, x, by)) return true;
        KlrInsn *after = iy;
        if (iy && iy->code == OP_IR_PHI) after = NULL;
        return _used_after(by, x, after);
    }

    if (klr_dominates(&ctx->domtree, by, bx)) {
        if (!_value_live_in(fn, y, bx)) return false;
        if (_value_live_out(ctx, y, bx)) return true;
        KlrInsn *after = ix;
        if (ix && ix->code == OP_IR_PHI) after = NULL;
        return _used_after(bx, y, after);
    }

    return false;
}

static KlrCongruenceMember *_find_member(KlrCoalesceContext *ctx, KlrCongruenceValue *cong_val)
{
    KlrCongruenceMember key = { .key = cong_val, .cls = NULL };
    hashmap_entry_init(&key, mem_hash(&cong_val->val, sizeof(KlrValue *)));
    return hashmap_get(&ctx->member_map, &key);
}

static KlrCongruenceMember *_find_member_by_ssa(KlrCoalesceContext *ctx, KlrValue *val)
{
    KlrCongruenceValue dummy_val = { .val = val };
    return _find_member(ctx, &dummy_val);
}

static void _register_value(KlrValue *val, KlrCoalesceContext *ctx)
{
    if (_find_member_by_ssa(ctx, val)) {
        log_info("[COALESCE] Value already registered: %s", klr_value_name(val));
        return;
    }

    /* 1. Allocate the profile ledger */
    KlrCongruenceValue *cong_val = mm_alloc_obj(cong_val);
    cong_val->val = val;
    vector_push_back(&ctx->values, &cong_val);

    /* 2. Allocate the empty singleton class container */
    KlrCongruenceClass *cls = mm_alloc_obj(cls);
    cls->repr = cong_val;
    vector_init_ptr(&cls->members);

    /* 3. Allocate the member directory mapping block */
    KlrCongruenceMember *member = mm_alloc_obj(member);
    hashmap_entry_init(member, mem_hash(&val, sizeof(KlrValue *)));
    member->key = cong_val;
    member->cls = cls;

    vector_push_back(&cls->members, &member);

    hashmap_put(&ctx->member_map, member);

    log_info("[COALESCE] Registered value: %s", klr_value_name(val));
}

/* returns its canonical representative profile. */
static KlrCongruenceValue *_find_repr(KlrCoalesceContext *ctx, KlrValue *val)
{
    KlrCongruenceMember *member = _find_member_by_ssa(ctx, val);
    ASSERT(member && member->cls && member->cls->repr);
    return member->cls->repr;
}

static bool _check_interference(KlrCoalesceContext *ctx, KlrCongruenceClass *dst,
                                KlrCongruenceClass *src)
{
    int dst_size = vector_size(&dst->members);
    int src_size = vector_size(&src->members);

    /* Match every single member from dst against every member in src */
    for (int i = 0; i < dst_size; i++) {
        KlrCongruenceMember *m_dst = vector_get(&dst->members, i);

        for (int j = 0; j < src_size; j++) {
            KlrCongruenceMember *m_src = vector_get(&src->members, j);

            if (_values_interfere(ctx, m_dst->key->val, m_src->key->val)) {
                return true;
            }
        }
    }
    return false;
}

static KlrCongruenceClass *_get_class(KlrCoalesceContext *ctx, KlrCongruenceValue *cong_val)
{
    KlrCongruenceMember *member = _find_member(ctx, cong_val);
    ASSERT(member && member->cls);
    return member->cls;
}

/* Elect Leader: Implements election heuristics (PHI Node Priority + Size Balance).
 * Evaluates both classes and orders them such that the optimal leader remains cls_dst,
 * significantly reducing dynamic vector allocation overhead across fixpoint runs.
 */
static void _elect_leader(KlrCongruenceClass **cls_dst_p, KlrCongruenceClass **cls_src_p)
{
    KlrCongruenceClass *cls_dst = *cls_dst_p;
    KlrCongruenceClass *cls_src = *cls_src_p;

    bool swap_needed = false;
    bool is_phi_dst = klr_is_phi(cls_dst->repr->val);
    bool is_phi_src = klr_is_phi(cls_src->repr->val);

    if (is_phi_dst != is_phi_src) {
        /* Force the PHI node instruction to always sit on the canonical throne */
        swap_needed = (!is_phi_dst && is_phi_src);
    } else {
        /* Heuristic: Merge the smaller vector roster into the larger vector roster */
        swap_needed = (vector_size(&cls_dst->members) < vector_size(&cls_src->members));
    }

    if (swap_needed) {
        *cls_dst_p = cls_src;
        *cls_src_p = cls_dst;
    }
}

/* Union Class: Transfers all members from src to dst and destroys src roster.
 * Leverages an overhead-free O(1) While-Pop strategy to enforce absolute memory safety.
 */
static void _union_class(KlrCongruenceClass *cls_dst, KlrCongruenceClass *cls_src)
{
    /* Pop elements from the back to preserve array memory boundaries and avoid shifts */
    KlrCongruenceMember *member;
    vector_foreach(member, &cls_src->members) {
        /* Re-map member's active ledger directly to the victor class: flat O(1) jump */
        member->cls = cls_dst;
        /* Insert the student seamlessly into the target destination class master roster */
        vector_push_back(&cls_dst->members, &member);
    }

    /* Teardown: Source vector length is 0. Safely clean up its container shell footprint */
    vector_fini(&cls_src->members);
}

static bool _try_merge(KlrCoalesceContext *ctx, KlrCongruenceValue *dst, KlrCongruenceValue *src)
{
    if (dst == src) return false;

    KlrCongruenceClass *cls_dst = _get_class(ctx, dst);
    KlrCongruenceClass *cls_src = _get_class(ctx, src);

    /*
     * Already in the same class: do not merge. The dst/src pointers may
     * differ yet refer to the same class -- the repr held by the caller can
     * go stale after a previous merge (including a leader swap). Allowing
     * it would let _union_class(A, A) self-merge, emptying the member list
     * and spinning the fixed-point loop forever.
     */
    if (cls_dst == cls_src) return false;

    /* Direct double-pointer swap layout dynamically aligns the leader ranking */
    _elect_leader(&cls_dst, &cls_src);

    /* a PHI read inside a block keeps its optionality: the class local would retype it */
    if (_phi_optional_clash(cls_dst, cls_src)) return false;

    /* Terminate merging path immediately on true overlap interference */
    if (_check_interference(ctx, cls_dst, cls_src)) return false;

    /* Execution: combines ranges securely */
    _union_class(cls_dst, cls_src);

    return true;
}

/* Dump Congruence Classes: Exhaustively dumps all registered active congruence classes and
 * members. Relies on the unique leader-identity match to completely filter out duplicate
 * iterations, creating a clean, hierarchical topological layout for comprehensive validation
 * tracking.
 */
static void _dump_congruence_classes(KlrCoalesceContext *ctx, const char *phase_tag)
{
    log_info("[COALESCE] ========================================================");
    log_info("[COALESCE] >>> CONGRUENCE ROSTER SNAPSHOT [%s] <<<", phase_tag);
    log_info("[COALESCE] ========================================================");

    int class_counter = 0;

    HashMapIter it;
    hashmap_iter_init(&ctx->member_map, &it, 0, 1);

    while (hashmap_iter_next(&it)) {
        /* Adjust the function call to match your actual iterator macro layout if required */
        KlrCongruenceMember *member = (KlrCongruenceMember *)hashmap_iter_entry(&it);
        if (!member || !member->cls) {
            continue;
        }

        KlrCongruenceClass *cls = member->cls;

        /* Dedup Gate: Only dump the class when the traversed member profile acts as the supreme
         * Leader
         */
        if (member->key != cls->repr) {
            continue;
        }

        class_counter++;
        int class_size = vector_size(&cls->members);

        log_info("[COALESCE] Class #%d [Leader repr: %s, Members: %d]", class_counter,
                 klr_value_name(cls->repr->val), class_size);

        /* Step inside the class master roster vector to dump all active sub-members */
        for (int i = 0; i < class_size; i++) {
            KlrCongruenceMember *sub_m = vector_get(&cls->members, i);
            ASSERT(sub_m && sub_m->key);

            log_info("[COALESCE]   └─ Member %d: %s", i + 1, klr_value_name(sub_m->key->val));
        }
    }

    log_info("[COALESCE] ========================================================");
    log_info("[COALESCE] Snapshot [%s] Summary: Partitioned dataflow tree into %d active classes.",
             phase_tag, class_counter);
    log_info("[COALESCE] ========================================================");
}

/* Collect Final Classes: Traverses the member map and harvests the uniquely converged
 * class containers into the context's classes array. Uses the leader-identity match
 * to ensure absolute uniqueness and zero duplication, preparing for the downstream De-SSA pass.
 */
static void _collect_final_classes(KlrCoalesceContext *ctx)
{
    HashMapIter it;
    hashmap_iter_init(&ctx->member_map, &it, 0, 1);

    while (hashmap_iter_next(&it)) {
        KlrCongruenceMember *member = (KlrCongruenceMember *)hashmap_iter_entry(&it);
        if (!member || !member->cls) {
            continue;
        }

        KlrCongruenceClass *cls = member->cls;

        /* only harvest the class block when the traversed
         * member profile matches the supreme Representative (repr) leader itself!
         */
        if (member->key != cls->repr) {
            continue;
        }

        vector_push_back(&ctx->final_classes, &cls);
    }
}

static void klr_coalesce_run_analysis(KlrFunc *fn, KlrCoalesceContext *ctx)
{
    bool changed = true;
    int iteration_count = 0;

    _dump_congruence_classes(ctx, "INITIAL_STATE");

    log_info("[COALESCE] Launching fixed-point iteration pass driver engine...");

    while (changed) {
        changed = false;
        iteration_count++;

        KlrBasicBlock *bb;
        basic_block_foreach(bb, fn) {
            KlrInsn *op;
            insn_foreach(op, bb) {
                if (op->code != OP_IR_PHI) break;

                KlrCongruenceValue *repr_dst = _find_repr(ctx, (KlrValue *)op);

                KlrValue *oper;
                insn_oper_value_foreach(oper, op) {
                    KlrCongruenceValue *repr_src = _find_repr(ctx, oper);
                    /* Try Merge triggers the interval overlap check and migration engine */
                    if (_try_merge(ctx, repr_dst, repr_src)) {
                        changed = true;
                        /* phi may have joined the operand's class; refresh the repr to avoid a
                         * stale one */
                        repr_dst = _find_repr(ctx, (KlrValue *)op);
                        log_info("[COALESCE] Success: Merged %s with operand %s in iteration %d",
                                 klr_value_name((KlrValue *)op), klr_value_name(oper),
                                 iteration_count);
                    }
                }
            }
        }
    }

    log_info("[COALESCE] Analysis successfully converged after %d total iterations.",
             iteration_count);

    _dump_congruence_classes(ctx, "OPTIMIZED_FINAL_STATE");

    _collect_final_classes(ctx);
}

static int _member_equal_(void *e1, void *e2)
{
    KlrCongruenceMember *m1 = e1;
    KlrCongruenceMember *m2 = e2;
    return m1->key->val == m2->key->val;
}

static void klr_coalesce_context_init(KlrCoalesceContext *ctx)
{
    vector_init_ptr(&ctx->values);
    vector_init_ptr(&ctx->final_classes);
    hashmap_init(&ctx->member_map, _member_equal_);
}

static void klr_coalesce_context_fini(KlrCoalesceContext *ctx)
{
    /* the congruence classes are mm objects, but their member rosters are
     * malloc-backed; vector_fini is idempotent, so shared classes are safe */
    HashMapIter it;
    hashmap_iter_init(&ctx->member_map, &it, 0, 1);
    while (hashmap_iter_next(&it)) {
        KlrCongruenceMember *m = (KlrCongruenceMember *)hashmap_iter_entry(&it);
        vector_fini(&m->cls->members);
    }

    vector_fini(&ctx->values);
    vector_fini(&ctx->final_classes);
    hashmap_fini(&ctx->member_map, NULL, NULL);
}

static KlrCongruenceClass *_class_of(KlrCoalesceContext *ctx, KlrValue *val)
{
    KlrCongruenceMember *member = _find_member_by_ssa(ctx, val);
    return member ? member->cls : NULL;
}

/* The local holding `val` once the PHIs are gone, NULL if it keeps its own register */
static KlrValue *_loc_of(KlrCoalesceContext *ctx, KlrValue *val)
{
    /* a constant may join a class as a bridge but is never stored in its local */
    if (_is_const_like(val)) return NULL;
    KlrCongruenceClass *cls = _class_of(ctx, val);
    return cls ? cls->lc : NULL;
}

static bool _phi_is_dead(KlrInsn *phi) { return list_empty(&phi->use_list); }

/* A class needs a local as soon as it carries one live PHI, even a singleton one:
   every PHI has to be eliminated */
static bool _class_needs_local(KlrCongruenceClass *cls)
{
    KlrCongruenceMember *member;
    vector_foreach(member, &cls->members) {
        KlrValue *val = member->key->val;
        if (klr_is_phi(val) && !_phi_is_dead((KlrInsn *)val)) return true;
    }
    return false;
}

/* Collect the copies the edge `pred -> bb` needs for the PHIs of `bb`. An operand of the
   PHI's own class is already in the local (written at its definition), so only the
   others are copied: constants, and values of another class or of no class at all */
static void _collect_edge_copies(KlrCoalesceContext *ctx, KlrBasicBlock *pred, KlrBasicBlock *bb,
                                 Vector *copies)
{
    KlrInsn *phi;
    insn_foreach(phi, bb) {
        if (phi->code != OP_IR_PHI) break;
        if (_phi_is_dead(phi)) continue;

        KlrCongruenceClass *cls = _class_of(ctx, (KlrValue *)phi);
        ASSERT(cls && cls->lc);

        for (int i = 0; i < phi->num_opers; i++) {
            if (phi->phi_preds[i] != pred) continue;

            KlrValue *src = insn_oper_value(phi, i);
            if (!_is_const_like(src) && _class_of(ctx, src) == cls) continue;

            bool dup = false;
            PhiCopy *c;
            vector_foreach_ptr(c, copies) {
                if (c->dst == cls->lc) {
                    ASSERT(c->src == src);
                    dup = true;
                    break;
                }
            }
            if (dup) continue;

            PhiCopy copy = { .cls = cls, .dst = cls->lc, .src = src, .loc = _loc_of(ctx, src) };
            vector_push_back(copies, &copy);
        }
    }
}

/* Is the SSA value `val` live on entry to `bb`? Walks back from each use to the definition. */
static bool _value_live_in(KlrFunc *fn, KlrValue *val, KlrBasicBlock *bb)
{
    if (_is_const_like(val)) return false;

    /* a parameter is defined before the entry block */
    KlrBasicBlock *def_bb = klr_is_insn(val) ? ((KlrInsn *)val)->bb : NULL;
    if (bb == def_bb) return false;

    KlrBasicBlock *blk;
    basic_block_foreach(blk, fn) {
        blk->visited = 0;
    }

    Vector work;
    vector_init_ptr(&work);

    KlrUse *use;
    use_foreach(use, val) {
        KlrInsn *insn = use->insn;
        if (insn->code == OP_IR_PHI) {
            /* a PHI operand is read at the end of the predecessor it comes from */
            int index = use->oper - insn->opers;
            if (index >= insn->filled) continue;
            blk = insn->phi_preds[index];
        } else {
            blk = insn->bb;
        }
        if (blk != def_bb) vector_push_back(&work, &blk);
    }

    bool live = false;
    while (!live && vector_size(&work) > 0) {
        vector_pop_back(&work, &blk);
        if (blk->visited) continue;
        blk->visited = 1;
        if (blk == bb) {
            live = true;
            break;
        }
        KlrBasicBlock *pred;
        bb_pred_foreach(pred, blk) {
            if (pred != def_bb && pred != fn->sbb) vector_push_back(&work, &pred);
        }
    }

    vector_fini(&work);
    return live;
}

/* Does the edge `pred -> succ` still need the old content of the local of `cls`? */
static bool _class_live_on_edge(KlrFunc *fn, KlrCoalesceContext *ctx, KlrCongruenceClass *cls,
                                KlrBasicBlock *pred, KlrBasicBlock *succ)
{
    KlrCongruenceMember *member;
    vector_foreach(member, &cls->members) {
        if (_value_live_in(fn, member->key->val, succ)) return true;
    }

    /* a PHI of the class fed, on this edge, by a value of the class: nothing is copied,
       the local itself carries the value across the edge */
    KlrInsn *phi;
    insn_foreach(phi, succ) {
        if (phi->code != OP_IR_PHI) break;
        if (_phi_is_dead(phi) || _class_of(ctx, (KlrValue *)phi) != cls) continue;
        for (int i = 0; i < phi->num_opers; i++) {
            if (phi->phi_preds[i] != pred) continue;
            KlrValue *src = insn_oper_value(phi, i);
            if (!_is_const_like(src) && _class_of(ctx, src) == cls) return true;
        }
    }
    return false;
}

/* Would moving the copies above `insn` change what they or `insn` see? */
static bool _copies_clash(KlrCoalesceContext *ctx, Vector *copies, KlrInsn *insn)
{
    PhiCopy *c;
    vector_foreach_ptr(c, copies) {
        /* a copy reads the value `insn` defines */
        if (c->src == (KlrValue *)insn) return true;
    }

    for (int i = 0; i < insn->num_opers; i++) {
        KlrValue *val = insn_oper_value(insn, i);
        if (!val || klr_is_block(val)) continue;

        bool is_def = (insn->code == OP_MOVE && i == 0);
        KlrValue *loc = is_def ? val : _loc_of(ctx, val);
        if (!loc && klr_is_local(val)) loc = val;
        if (!loc) continue;

        vector_foreach_ptr(c, copies) {
            /* `insn` reads a local a copy writes */
            if (c->dst == loc) return true;
            /* `insn` writes a local a copy reads */
            if (is_def && c->loc == loc) return true;
        }
    }
    return false;
}

/*
 * Does the terminator of `pred` read a local that one of the copies writes?
 * Copies placed in `pred` run before its terminator, so a branch condition
 * living in the destination local would be overwritten and the wrong edge
 * taken (gh-181). Such copies must go to a split edge block instead.
 */
static bool _term_reads_copy_dst(KlrCoalesceContext *ctx, KlrBasicBlock *pred, Vector *copies)
{
    KlrInsn *term = insn_last(pred);

    for (int i = 0; i < term->num_opers; i++) {
        KlrValue *val = insn_oper_value(term, i);
        if (!val || klr_is_block(val)) continue;

        KlrValue *loc = _loc_of(ctx, val);
        if (!loc && klr_is_local(val)) loc = val;
        if (!loc) continue;

        PhiCopy *c;
        vector_foreach_ptr(c, copies) {
            if (c->dst == loc) return true;
        }
    }
    return false;
}

/* Position the builder at the exit of `bb`, where the copies of its out-edge(s) go.
 * The copies go above the branch condition when they can, so that the compare still
 * sits right before the branch (needed by the fusion); they cannot when the
 * instructions in between produce a copied value or read/write a copied local.
 */
static void _builder_at_exit(KlrBuilder *bldr, KlrCoalesceContext *ctx, KlrBasicBlock *bb,
                             Vector *copies)
{
    KlrInsn *term = insn_last(bb);
    ASSERT(insn_is_terminator(term));

    KlrInsn *anchor = term;
    if (term->code == OP_IR_JMP_COND) {
        KlrValue *cond = insn_oper_value(term, 0);
        if (klr_is_insn(cond) && ((KlrInsn *)cond)->bb == bb) {
            anchor = (KlrInsn *)cond;
            for (KlrInsn *insn = anchor; insn != term; insn = insn_next(insn, bb)) {
                if (_copies_clash(ctx, copies, insn)) {
                    anchor = term;
                    break;
                }
            }
        }
    }

    klr_builder_before(bldr, anchor);
}

/* Insert an empty block on the critical edge `pred -> succ`, return it */
static KlrBasicBlock *_split_edge(KlrBasicBlock *pred, KlrBasicBlock *succ)
{
    KlrBasicBlock *mid = klr_add_block(pred, "phi-copy");

    KlrInsn *term = insn_last(pred);
    for (int i = 0; i < term->num_opers; i++) {
        KlrValue *val = insn_oper_value(term, i);
        if (val == (KlrValue *)succ) set_operand_at(term, i, (KlrValue *)mid);
    }

    /*
     * Retarget the edges in place to keep the order of pred's out-edges. A branch
     * with both targets alike has two edges to the same block; both move to mid,
     * so the copies run on either path.
     */
    KlrEdge *edge = klr_find_edge(pred, succ);
    ASSERT(edge);
    while (edge) {
        list_remove(&edge->in_link);
        --succ->num_inedges;
        edge->dst = mid;
        list_push_back(&mid->in_edges, &edge->in_link);
        ++mid->num_inedges;
        edge = klr_find_edge(pred, succ);
    }

    KlrBuilder bldr;
    klr_builder_head(&bldr, mid);
    klr_build_jmp(&bldr, succ);

    KlrInsn *phi;
    insn_foreach(phi, succ) {
        if (phi->code != OP_IR_PHI) break;
        for (int i = 0; i < phi->filled; i++) {
            if (phi->phi_preds[i] == pred) phi->phi_preds[i] = mid;
        }
    }

    log_info("[COALESCE] Split critical edge %s -> %s", klr_block_name(pred), klr_block_name(succ));
    return mid;
}

/* Emit the copies of one edge. They are a parallel copy: every source is read before any
 * destination is written. A copy goes out once no pending copy still reads its
 * destination; when only cycles are left (e.g. `a, b = b, a`), the content of one
 * destination is saved into a temporary first.
 */
static void _emit_parallel_copy(KlrBuilder *bldr, KlrBasicBlock *entry_bb, Vector *copies)
{
    int n = vector_size(copies);
    PhiCopy *pc = VECTOR_ITEMS(copies, PhiCopy);

    while (n > 0) {
        int i;
        for (i = 0; i < n; i++) {
            bool busy = false;
            for (int j = 0; j < n; j++) {
                if (j != i && pc[j].loc == pc[i].dst) {
                    busy = true;
                    break;
                }
            }
            if (!busy) break;
        }

        if (i < n) {
            klr_build_move(bldr, pc[i].dst, pc[i].src);
            pc[i] = pc[--n];
            continue;
        }

        KlrValue *dst = pc[0].dst;
        KlrValue *saved = NULL;
        for (int j = 0; j < n; j++) {
            if (pc[j].loc == dst) {
                saved = pc[j].src;
                break;
            }
        }
        ASSERT(saved);

        char name[64];
        snprintf(name, sizeof(name), "tmp.%s", klr_value_name(dst) + 1);
        KlrBuilder local_bldr;
        klr_builder_head(&local_bldr, entry_bb);
        KlrValue *tmp = klr_build_local_var(&local_bldr, dst->ts, atom(name));
        /* keep the declaration ahead of the move when both land at the entry head */
        if (bldr->it == &entry_bb->insn_list) bldr->it = &((KlrInsn *)tmp)->bb_link;

        /* `saved` is renamed to `dst` by PHASE B: this saves the old content of `dst` */
        klr_build_move(bldr, tmp, saved);
        log_info("[COALESCE] Broke a copy cycle on %s with %s", klr_value_name(dst),
                 klr_value_name(tmp));

        for (int j = 0; j < n; j++) {
            if (pc[j].loc == dst) {
                pc[j].src = tmp;
                pc[j].loc = NULL;
            }
        }
    }
}

/* Place the copies of all out-edges of `pred` */
static void _place_edge_copies(KlrFunc *fn, KlrCoalesceContext *ctx, KlrBasicBlock *pred,
                               KlrBasicBlock *entry_bb)
{
    int nsucc = pred->num_outedges;
    if (nsucc == 0) return;

    KlrBasicBlock *succs[nsucc];
    Vector copies[nsucc];
    bool any = false;
    bool one_target = true;

    int k = 0;
    KlrEdge *edge;
    edge_out_foreach(edge, pred) {
        succs[k] = edge->dst;
        vector_init(&copies[k], sizeof(PhiCopy));
        if (k > 0 && succs[k] != succs[0]) one_target = false;
        /* a branch with both targets alike has two edges to the same block */
        bool seen = false;
        for (int j = 0; j < k; j++) {
            if (succs[j] == succs[k]) seen = true;
        }
        if (!seen) _collect_edge_copies(ctx, pred, succs[k], &copies[k]);
        if (vector_size(&copies[k]) > 0) any = true;
        k++;
    }
    ASSERT(k == nsucc);

    if (!any) goto out;

    KlrBuilder bldr;

    if (one_target) {
        if (!_term_reads_copy_dst(ctx, pred, &copies[0])) {
            _builder_at_exit(&bldr, ctx, pred, &copies[0]);
            _emit_parallel_copy(&bldr, entry_bb, &copies[0]);
            goto out;
        }

        /*
         * The terminator reads a copied local (a branch with both targets alike):
         * the copies cannot run in `pred`, give the edge its own block.
         */
        KlrBasicBlock *mid = _split_edge(pred, succs[0]);
        klr_builder_before(&bldr, insn_last(mid));
        _emit_parallel_copy(&bldr, entry_bb, &copies[0]);
        goto out;
    }

    /* Several successors: the copies may still run in `pred`, before the branch, if every
       other successor either wants the very same copy or does not need the old content
       of the destination; otherwise each edge with copies gets its own block. */
    Vector all;
    vector_init(&all, sizeof(PhiCopy));
    bool hoist = true;

    for (int s = 0; hoist && s < nsucc; s++) {
        PhiCopy *c;
        vector_foreach_ptr(c, &copies[s]) {
            PhiCopy *u;
            bool found = false;
            vector_foreach_ptr(u, &all) {
                if (u->dst == c->dst) {
                    if (u->src != c->src) hoist = false;
                    found = true;
                    break;
                }
            }
            if (!hoist) break;
            if (!found) vector_push_back(&all, c);
        }
    }

    for (int i = 0; hoist && i < vector_size(&all); i++) {
        PhiCopy *c = vector_get_ptr(&all, i);
        for (int s = 0; s < nsucc; s++) {
            bool wanted = false;
            PhiCopy *u;
            vector_foreach_ptr(u, &copies[s]) {
                if (u->dst == c->dst) wanted = true;
            }
            if (wanted) continue;
            if (_class_live_on_edge(fn, ctx, c->cls, pred, succs[s])) {
                hoist = false;
                break;
            }
        }
    }

    /*
     * The terminator reads a local a copy writes: hoisted copies would run before
     * the branch and overwrite its condition (gh-181), so split the edges instead.
     */
    if (hoist && _term_reads_copy_dst(ctx, pred, &all)) hoist = false;

    if (hoist) {
        _builder_at_exit(&bldr, ctx, pred, &all);
        _emit_parallel_copy(&bldr, entry_bb, &all);
    } else {
        for (int s = 0; s < nsucc; s++) {
            if (vector_size(&copies[s]) == 0) continue;
            KlrBasicBlock *mid = _split_edge(pred, succs[s]);
            klr_builder_before(&bldr, insn_last(mid));
            _emit_parallel_copy(&bldr, entry_bb, &copies[s]);
        }
    }
    vector_fini(&all);

out:
    for (int s = 0; s < nsucc; s++) {
        vector_fini(&copies[s]);
    }
}

/* Re-maps and flattens instruction operands using Def-Use chains.
 * For every class holding a live PHI:
 *   1. Creates ONE local in entry block as the class carrier
 *   2. Stores each non-PHI member into %lc at its definition, and copies every other
 *      PHI operand into %lc on the edge it arrives by (a parallel copy per edge,
 *      splitting the edge when it is critical)
 *   3. Replaces all uses of the members with %lc
 * PHI instructions themselves are NOT deleted (De-SSA responsibility).
 */
/*
func @test9(%a int64, %b int64) int64 {
  %bb0(entry):
        %0 = cmpgt %b int64, 0 int64
        branch %0 bool, label %bb1, label %bb2

  %bb1(if-then):                                  ;; preds = %bb0
        %1 = add %a int64, 1 int64
        jmp label %bb2

  %bb2(while-cond):                               ;; preds = %bb1, %bb0
        %x.phi.0 = phi %1 int64, %a int64
        %2 = cmplt %x.phi.0 int64, 10 int64
        branch %2 bool, label %bb3, label %bb4

  %bb3(while-body):                               ;; preds = %bb2, %bb3
        %x.phi.1 = phi %x.phi.0 int64, %3 int64
        %3 = add %x.phi.1 int64, 2 int64
        %4 = cmplt %3 int64, 10 int64
        branch %4 bool, label %bb3, label %bb4

  %bb4(while-end):                                ;; preds = %bb2, %bb3
        %x.phi.2 = phi %x.phi.0 int64, %3 int64
        ret %x.phi.2 int64
}

func @test9(%a int64, %b int64) int64 {
  %bb0(entry):
        %lc = local int64          ; ← Step 1
        move %lc, %a               ; ← %x.phi.0 pred bb0
        %0 = cmpgt %b int64, 0 int64
        branch %0 bool, label %bb1, label %bb2

  %bb1(if-then):
        %1 = add %a int64, 1 int64
        move %lc, %1               ; ← %x.phi.0 pred bb1
        jmp label %bb2

  %bb2(while-cond):
        %x.phi.0 = phi %1 int64, %a int64   ; ← dead PHI, awaits DCE
        move %lc, %x.phi.0         ; ← %x.phi.1/%x.phi.2 pred bb2
        %2 = cmplt %lc int64, 10 int64      ; ← use replaced
        branch %2 bool, label %bb3, label %bb4

  %bb3(while-body):
        %x.phi.1 = phi %x.phi.0 int64, %3 int64  ; ← dead PHI
        %3 = add %lc int64, 2 int64              ; ← use replaced
        move %lc, %3               ; ← %x.phi.1/%x.phi.2 pred bb3
        %4 = cmplt %3 int64, 10 int64
        branch %4 bool, label %bb3, label %bb4

  %bb4(while-end):
        %x.phi.2 = phi %x.phi.0 int64, %3 int64  ; ← dead PHI
        ret %lc int64                            ; ← use replaced
}
*/

/*
 * A local member is stored where it is assigned, never where it is declared:
 * the declaration is not a definition point and its assignment may sit in a
 * later block, so reading the local there is a use-before-def (gh-167).
 * Every defining instruction of the local is followed by a copy into the
 * class local; PHASE B keeps the source of such a copy like any other
 * move(lc, val).
 *
 * The copy reads the assigned value itself when that value already has the
 * local's type: the local then keeps no other reader and DCE erases it with
 * its stores. Without a mismatch, a value of another number type is copied
 * through the local, which carries the conversion. An optionality mismatch
 * (gh-163) keeps the readers on the local and copies the assigned value
 * directly, as the -O1 unwrap does: the copy into the class local then carries
 * both the number conversion and the optional wrap.
 */
static void _store_local_class(KlrValue *lc, KlrValue *local)
{
    bool mismatch = _optional_mismatch(local->ts, lc->ts);

    KlrUse *def, *next;
    list_foreach_safe(def, next, use_link, &local->def_list) {
        KlrInsn *insn = def->insn;

        KlrValue *src = local;
        if (insn->code == OP_MOVE) {
            KlrValue *moved = insn_oper_value(insn, 1);
            if (mismatch || moved->ts == local->ts) src = moved;
        }

        KlrBuilder bldr;
        klr_builder_at(&bldr, insn);
        klr_build_move(&bldr, lc, src);
    }
}

static void klr_coalesce_rewrite(KlrFunc *fn, KlrCoalesceContext *ctx)
{
    log_info("[COALESCE] Re-mapping IR operands based on high-efficiency Def-Use chains...");

    KlrBasicBlock *entry_bb = klr_entry_block(fn);
    KlrCongruenceClass *cls;

    /* Step 1: Create ONE local per class in entry block.
     * Name derived from leader to ensure uniqueness and debuggability.
     * e.g., leader "%x.phi.0" → local name "lc.x.phi.0"
     */
    vector_foreach(cls, &ctx->final_classes) {
        ASSERT(cls->repr);

        if (!_class_needs_local(cls)) continue;

        /* The winning representative value serves as the supreme target across the whole group */
        KlrValue *leader_val = cls->repr->val;

        char lc_name[64];
        snprintf(lc_name, sizeof(lc_name), "lc.%s", klr_value_name(leader_val) + 1);

        KlrBuilder bldr;
        klr_builder_head(&bldr, entry_bb);
        cls->lc = klr_build_local_var(&bldr, leader_val->ts, atom(lc_name));

        log_info("[COALESCE] Created local %s for class led by %s (%d members)",
                 klr_value_name(cls->lc), klr_value_name(leader_val), vector_size(&cls->members));
    }

    /*
     * PHASE A: Insert moves (READ-ONLY on PHI operands)
     * Runs to completion before PHASE B rewrites anything, so a PHI operand is always
     * the original SSA value and phi_preds[i] still names the block it arrives from.
     *
     * A1: a value coalesced into a class is stored into the class local where it is
     *     defined: right after its instruction, or at the entry for a parameter. The
     *     classes do not interfere, so the local still holds it wherever it is read.
     */
    vector_foreach(cls, &ctx->final_classes) {
        if (!cls->lc) continue;
        KlrValue *lc = cls->lc;

        KlrCongruenceMember *member;
        vector_foreach(member, &cls->members) {
            KlrValue *val = member->key->val;
            if (_is_const_like(val) || klr_is_phi(val)) continue;

            if (klr_is_local(val)) {
                _store_local_class(lc, val);
                continue;
            }

            KlrBuilder bldr;
            if (klr_is_param(val)) {
                klr_builder_at(&bldr, (KlrInsn *)lc);
            } else {
                ASSERT(klr_is_insn(val));
                klr_builder_at(&bldr, (KlrInsn *)val);
            }
            klr_build_move(&bldr, lc, val);

            log_info("[COALESCE] Stored %s into %s at its definition", klr_value_name(val),
                     klr_value_name(lc));
        }
    }

    /*
     * A2: every other PHI operand (a constant, or a value living outside the class) is
     *     copied on the edge it arrives by, never at its definition: there it would also
     *     run on the paths not leading to the PHI, and before the values it overwrites
     *     have been read (`a, b = b, a` in a loop). The blocks are listed first because
     *     splitting a critical edge adds blocks.
     */
    Vector blocks;
    vector_init_ptr(&blocks);
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        vector_push_back(&blocks, &bb);
    }
    vector_foreach(bb, &blocks) {
        _place_edge_copies(fn, ctx, bb, entry_bb);
    }
    vector_fini(&blocks);

    /*
     * PHASE B: Replace uses (MUTATION)
     * Moves are already inserted with correct original sources.
     * Now safe to mutate Use chains without affecting Phase A.
     */
    vector_foreach(cls, &ctx->final_classes) {
        if (!cls->lc) continue;
        KlrValue *lc = cls->lc;

        KlrCongruenceMember *member;
        vector_foreach(member, &cls->members) {
            ASSERT(member->key && member->key->val);
            KlrValue *val = member->key->val;

            if (_is_const_like(val)) continue;

            if (klr_is_insn(val)) {
                KlrInsn *_insn = (KlrInsn *)val;

                /* ONLY process PHI nodes. Non-PHI members are untouched. */
                if (_insn->code == OP_IR_PHI) {
                    /* Replace ONLY uses of this eliminated PHI with %lc */
                    replace_all_uses_with(lc, val);
                    continue;
                }
                // Non-PHI instructions or parameters, fall through to the below logic.
            }

            /* Replace non-phi uses of this value with %lc.
             * Skip move(lc, val)'s src to avoid move(lc, lc).
             *
             * example:
             *   %1 = xxxx
             *   move %lc, %1        ← %1 is src, %lc is dst
             * move's %1 cannot be replaced by %lc, otherwise it becomes move(lc, lc).
             */
            KlrUse *use, *next;
            use_foreach_safe(use, next, val) {
                KlrInsn *insn = use->insn;

                /* Skip PHI operands — they are edge bindings, not replaceable uses */
                if (insn->code == OP_IR_PHI) continue;

                /* Preserve move(lc, val)'s src to avoid move(lc, lc) */
                if (insn->code == OP_MOVE) {
                    KlrValue *dst = insn_oper_value(insn, 0);
                    KlrValue *src = insn_oper_value(insn, 1);
                    if (src == val && dst == lc) continue;
                }

                /*
                 * a use whose optional-ness differs from the class local keeps
                 * reading the original value, see _optional_mismatch (gh-163)
                 */
                if (_optional_mismatch(val->ts, lc->ts)) continue;

                set_operand(use->oper, use->insn, lc);
            }
        }
    }

    log_info("[COALESCE] Core IR operand mutation complete. All redundant definitions flattened.");
}

/* phi coalescing optimization + de-ssa pass */
int klr_phi_coalescing_exit_ssa_pass(KlrFunc *fn)
{
    log_info("Starting phi coalescing pass for function: %s", fn->name);

    KlrCoalesceContext ctx;
    klr_coalesce_context_init(&ctx);
    ctx.fn = fn;
    klr_domtree_build(&ctx.domtree, fn);

    // 1. Collect all unique values (PHIs and their operands)
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *op;
        insn_foreach(op, bb) {
            if (op->code != OP_IR_PHI) break;

            _register_value((KlrValue *)op, &ctx);

            KlrValue *operand;
            insn_oper_value_foreach(operand, op) {
                _register_value(operand, &ctx);
            }
        }
    }

    // 2. Run transactional fixpoint convergence engine
    klr_coalesce_run_analysis(fn, &ctx);

    // 3. Rewrite the IR based on the analysis
    klr_coalesce_rewrite(fn, &ctx);

    // 4. Reclaim context resources
    klr_domtree_fini(&ctx.domtree);
    klr_coalesce_context_fini(&ctx);

    log_info("Finished phi coalescing pass for function: %s", fn->name);

    return 0;
}

#ifdef __cplusplus
}
#endif
