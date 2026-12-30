/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Full unroll (peel) of small counted loops on the SSA IR. First cut: only loops
 * with a CONSTANT trip count <= UNROLL_MAX_TRIPS are unrolled; partial unroll is
 * deferred. The arithmetic helpers (swap_rel, negate_rel, eval_rel, is_rel,
 * const_int_value, simulate, CountedLoop) are adapted from the pre-SSA unroll.c.
 *
 * A loop is the natural loop of a header H (looptree.h): the latch L is the only
 * pred of H dominated by H, the preheader P is the only pred outside the loop
 * (P may be the entry block). The loop is unrolled if:
 *   - it is innermost (no other back edge in its body),
 *   - it has a single latch and a single preheader, and every body block is
 *     entered only from the loop or from P (single entry),
 *   - the counter C is a phi in H 'phi (init from P), (S from L)' with a constant
 *     int init, and S is 'add|sub C, K' in a block dominating L,
 *   - an exit test 'branch (cmp C|S, limit)' in a block E dominating L, with a
 *     constant int limit, exits after K trips, 1 <= K <= UNROLL_MAX_TRIPS, and
 *     K * num_insns <= UNROLL_MAX_INSNS,
 *   - every use of a loop value outside the loop is either an operand of an
 *     existing phi in an exit block, or a direct operand in an exit block all of
 *     whose preds are loop blocks (a new phi can be inserted there).
 *
 * The loop is peeled K times before H: P enters the first copy, the back edge of
 * the k-th copy enters the (k+1)-th, the last copy's back edge enters the original
 * H (kept). The copies are NOT given constant counter values; the phis and insns
 * are cloned with correct operand mapping and the following SCCP/GVN fixpoint
 * folds the constants and removes the now unreachable original loop. The exits of
 * every copy are kept, so the result is always correct.
 *
 * Phi wiring is what makes this correct:
 *   - a copy k>0's header phi entry comes from the PREVIOUS copy's latch value
 *     (rewiring the preheader operand to the previous latch),
 *   - an exit block's existing phi grows one operand per copy in-edge,
 *   - a direct live-out use in an all-loop-pred exit block gets a new phi,
 *   - the original H's phi is rebuilt to read the last copy's latch value, since
 *     P was retargeted away and the last copy's back edge now enters H.
 */

#include <stdint.h>
#include "domtree.h"
#include "looptree.h"
#include "mm.h"
#include "opt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UNROLL_MAX_TRIPS    16
#define UNROLL_MAX_INSNS    256
#define UNROLL_MAX_PER_FUNC 8

typedef struct _PtrEntry {
    HashMapEntry hnode;
    void *key;
    void *val;
} PtrEntry;

static int _ptr_equal_(void *a, void *b) { return ((PtrEntry *)a)->key == ((PtrEntry *)b)->key; }

static void ptr_map_put(HashMap *map, void *key, void *val)
{
    PtrEntry *entry = mm_alloc_obj(entry);
    hashmap_entry_init(entry, mem_hash(&key, sizeof(void *)));
    entry->key = key;
    entry->val = val;
    PtrEntry *old = hashmap_put(map, entry);
    if (old) mm_free(old);
}

static void *ptr_map_get(HashMap *map, void *key)
{
    PtrEntry k = { .key = key };
    hashmap_entry_init(&k, mem_hash(&key, sizeof(void *)));
    PtrEntry *entry = hashmap_get(map, &k);
    if (!entry) return NULL;
    return entry->val;
}

static void _free_entry_(void *e, void *arg) { mm_free(e); }

static void ptr_map_fini(HashMap *map) { hashmap_fini(map, _free_entry_, NULL); }

typedef struct _SsaLoop {
    KlrDomTree *kdt;
    KlrFunc *fn;
    KlrBasicBlock *header;
    KlrBasicBlock *preheader;
    /* the only latch: the pred of H dominated by H */
    KlrBasicBlock *latch;
    char *in_loop;
    /* the body blocks, in function order */
    KlrBasicBlock **blocks;
    int num_blocks;
    int num_insns;
    int trips;
} SsaLoop;

typedef struct _CountedLoop {
    /* the counter phi in H and its step insn S = add|sub C, K */
    KlrInsn *counter;
    KlrInsn *step;
    int64_t init;
    int64_t step_delta;
    int64_t min, max;
    /* exit test: counter <rel> limit */
    int rel;
    int64_t limit;
    int exit_on_true;
    /* the test reads C (before the step) rather than S (after it) */
    int test_before_step;
} CountedLoop;

static int in_loop(SsaLoop *loop, KlrBasicBlock *bb) { return loop->in_loop[bb->dom_index]; }

static int is_loop_val(SsaLoop *loop, KlrValue *val)
{
    /* an operand slot may be NULL: jmp_cond keeps slot 1 reserved for fusion */
    if (!val) return 0;
    return klr_is_insn(val) && in_loop(loop, ((KlrInsn *)val)->bb);
}

/* the value of an int constant */
static int const_int_value(KlrValue *val, int64_t *out)
{
    if (!klr_is_const(val)) return 0;
    KlrConst *kc = (KlrConst *)val;
    if (kc->which != CONST_INT) return 0;
    *out = (int64_t)kc->ival;
    return 1;
}

static int is_rel(int code)
{
    return code == OP_BINARY_LT || code == OP_BINARY_LE || code == OP_BINARY_GT ||
           code == OP_BINARY_GE || code == OP_BINARY_EQ || code == OP_BINARY_NE;
}

static int swap_rel(int rel)
{
    switch (rel) {
        case OP_BINARY_LT:
            return OP_BINARY_GT;
        case OP_BINARY_LE:
            return OP_BINARY_GE;
        case OP_BINARY_GT:
            return OP_BINARY_LT;
        case OP_BINARY_GE:
            return OP_BINARY_LE;
        default:
            return rel;
    }
}

static int eval_rel(int rel, int64_t a, int64_t b)
{
    switch (rel) {
        case OP_BINARY_LT:
            return a < b;
        case OP_BINARY_LE:
            return a <= b;
        case OP_BINARY_GT:
            return a > b;
        case OP_BINARY_GE:
            return a >= b;
        case OP_BINARY_EQ:
            return a == b;
        default:
            return a != b;
    }
}

/* the number of header entries until the exit test is taken, 0 if too many */
static int simulate(CountedLoop *cl)
{
    int64_t v = cl->init;
    if (v < cl->min || v > cl->max) return 0;
    for (int trip = 1; trip <= UNROLL_MAX_TRIPS; trip++) {
        if (cl->test_before_step && eval_rel(cl->rel, v, cl->limit) == cl->exit_on_true)
            return trip;
        if (__builtin_add_overflow(v, cl->step_delta, &v)) return 0;
        if (v < cl->min || v > cl->max) return 0;
        if (!cl->test_before_step && eval_rel(cl->rel, v, cl->limit) == cl->exit_on_true)
            return trip;
    }
    return 0;
}

/* the operand value of `phi` coming from `pred`, NULL if none */
static KlrValue *phi_pred_value(KlrInsn *phi, KlrBasicBlock *pred)
{
    for (int i = 0; i < phi->filled; i++) {
        if (phi->phi_preds[i] == pred) return insn_oper_value(phi, i);
    }
    return NULL;
}

/* the number of edges from `src` to `dst` */
static int num_edges(KlrBasicBlock *src, KlrBasicBlock *dst)
{
    int n = 0;
    KlrEdge *edge;
    edge_out_foreach(edge, src) {
        if (edge->dst == dst) n++;
    }
    return n;
}

/* Does `bb` dominate every latch? With a single latch, just dominates(kdt, bb, L). */
static int dominates_latch(SsaLoop *loop, KlrBasicBlock *bb)
{
    return klr_dominates(loop->kdt, bb, loop->latch);
}

/*
 * The exit test 'branch (cmp C|S, limit)' in `bb`, comparing the counter C or its
 * step S against a constant int limit. Fills cl and returns 1 on a match.
 */
static int match_exit_test(SsaLoop *loop, KlrBasicBlock *bb, CountedLoop *cl)
{
    if (!dominates_latch(loop, bb)) return 0;

    KlrInsn *br = insn_last(bb);
    if (!br || !insn_is(br, OP_IR_JMP_COND)) return 0;
    KlrBasicBlock *then_bb = (KlrBasicBlock *)insn_oper_value(br, 2);
    KlrBasicBlock *else_bb = (KlrBasicBlock *)insn_oper_value(br, 3);
    int then_in = in_loop(loop, then_bb);
    int else_in = in_loop(loop, else_bb);
    if (then_in == else_in) return 0;
    cl->exit_on_true = !then_in;

    KlrValue *cond = insn_oper_value(br, 0);
    if (!klr_is_insn(cond)) return 0;
    KlrInsn *cmp = (KlrInsn *)cond;
    if (cmp->bb != bb || !is_rel(cmp->code) || cmp->num_opers != 2) return 0;

    KlrValue *lhs = insn_oper_value(cmp, 0);
    KlrValue *rhs = insn_oper_value(cmp, 1);
    KlrValue *counter = (KlrValue *)cl->counter;
    KlrValue *step = (KlrValue *)cl->step;
    int64_t limit;
    int rel = cmp->code;
    int before;
    if ((lhs == counter || lhs == step) && const_int_value(rhs, &limit)) {
        before = (lhs == counter);
    } else if ((rhs == counter || rhs == step) && const_int_value(lhs, &limit)) {
        before = (rhs == counter);
        rel = swap_rel(rel);
    } else {
        return 0;
    }

    cl->rel = rel;
    cl->limit = limit;
    cl->test_before_step = before;
    return 1;
}

/*
 * Recognize a counted loop. `loop` already has its body bitmap, preheader and
 * blocks from klr_find_loop. Returns the trip count (> 0) and fills `cl`, or 0.
 */
static int recognize(SsaLoop *loop)
{
    KlrDomTree *kdt = loop->kdt;
    KlrBasicBlock *header = loop->header;
    KlrBasicBlock *pre = loop->preheader;
    if (!pre) return 0;

    /* the single latch: the only in-loop pred of H dominated by H */
    KlrBasicBlock *latch = NULL;
    KlrEdge *edge;
    edge_in_foreach(edge, header) {
        KlrBasicBlock *src = edge->src;
        if (!klr_reachable(kdt, src) || !in_loop(loop, src)) continue;
        if (!klr_dominates(kdt, header, src)) continue;
        if (latch) return 0; /* multi-latch */
        latch = src;
    }
    if (!latch) return 0;
    loop->latch = latch;

    /* single entry: P enters H once, L enters H once, no other outside pred */
    if (num_edges(pre, header) != 1 || num_edges(latch, header) != 1) return 0;

    /* collect the body blocks and count insns; check innermost + single entry */
    loop->blocks = mm_alloc(sizeof(KlrBasicBlock *) * kdt->num_blocks);
    loop->num_blocks = 0;
    loop->num_insns = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, loop->fn) {
        if (!in_loop(loop, bb)) continue;
        loop->blocks[loop->num_blocks++] = bb;
        loop->num_insns += bb->num_insns;

        /* every body block is entered only from the loop, or H from P */
        edge_in_foreach(edge, bb) {
            KlrBasicBlock *src = edge->src;
            if (in_loop(loop, src)) continue;
            if (!(src == pre && bb == header)) return 0;
        }

        if (bb != header) {
            edge_out_foreach(edge, bb) {
                KlrBasicBlock *dst = edge->dst;
                /* an inner loop */
                if (dst != header && in_loop(loop, dst) && klr_dominates(kdt, dst, bb)) return 0;
            }
        }

        KlrInsn *insn;
        insn_foreach(insn, bb) {
            /*
             * no writes to a local in the loop: SSA versions are phis, a move
             * here would need a def rewrite this first cut does not do
             */
            for (int i = 0; i < insn->num_opers; i++) {
                if (insn_operand(insn, i)->use.is_def) return 0;
            }
        }
    }

    /*
     * live-out safety: every outside use of a loop value is an exit phi operand
     * or a direct operand in an exit block whose preds are all loop blocks
     */
    for (int i = 0; i < loop->num_blocks; i++) {
        KlrInsn *insn;
        insn_foreach(insn, loop->blocks[i]) {
            KlrUse *use;
            use_foreach(use, (KlrValue *)insn) {
                KlrBasicBlock *ub = use->insn->bb;
                if (in_loop(loop, ub)) continue;
                if (klr_is_phi((KlrValue *)use->insn)) {
                    /* an existing exit phi: the operand must come from a loop pred */
                    int idx = (int)(use->oper - use->insn->opers);
                    if (!in_loop(loop, use->insn->phi_preds[idx])) return 0;
                } else {
                    /* a direct use: every pred of ub must be a loop block */
                    edge_in_foreach(edge, ub) {
                        if (!in_loop(loop, edge->src)) return 0;
                    }
                    /* and the value must not already be merged by a phi in ub */
                    KlrInsn *p;
                    insn_foreach(p, ub) {
                        if (!klr_is_phi((KlrValue *)p)) break;
                        for (int j = 0; j < p->filled; j++) {
                            if (insn_oper_value(p, j) == (KlrValue *)insn) return 0;
                        }
                    }
                }
            }
        }
    }

    /* find the counter phi and its step, then an exit test reading them */
    KlrInsn *phi;
    insn_foreach(phi, header) {
        if (!klr_is_phi((KlrValue *)phi)) break;
        if (phi->filled != 2) continue;

        KlrValue *init_val = phi_pred_value(phi, pre);
        KlrValue *latch_val = phi_pred_value(phi, latch);
        int64_t init;
        if (!init_val || !const_int_value(init_val, &init)) continue;
        if (!latch_val || !klr_is_insn(latch_val)) continue;
        KlrInsn *step = (KlrInsn *)latch_val;
        if (!in_loop(loop, step->bb) || step->num_opers != 2) continue;
        if (!insn_is(step, OP_BINARY_ADD) && !insn_is(step, OP_BINARY_SUB)) continue;
        if (!dominates_latch(loop, step->bb)) continue;

        KlrValue *lhs = insn_oper_value(step, 0);
        KlrValue *rhs = insn_oper_value(step, 1);
        int64_t k, delta;
        if (lhs == (KlrValue *)phi && const_int_value(rhs, &k)) {
            if (insn_is(step, OP_BINARY_SUB)) {
                if (k == INT64_MIN) continue;
                delta = -k;
            } else {
                delta = k;
            }
        } else if (rhs == (KlrValue *)phi && insn_is(step, OP_BINARY_ADD) &&
                   const_int_value(lhs, &k)) {
            delta = k;
        } else {
            continue;
        }

        TypeSpec *ts = phi->ts;
        if (!ts || !type_is_int(ts)) continue;
        int bits = int_type_width(ts) * 8;
        if (bits <= 0 || bits > 64) continue;

        CountedLoop cand;
        memset(&cand, 0, sizeof(cand));
        cand.counter = phi;
        cand.step = step;
        cand.init = init;
        cand.step_delta = delta;
        cand.max = INT64_MAX;
        if (bits != 64) cand.max = ((int64_t)1 << (bits - 1)) - 1;
        cand.min = -cand.max - 1;

        for (int i = 0; i < loop->num_blocks; i++) {
            CountedLoop try = cand;
            if (!match_exit_test(loop, loop->blocks[i], &try)) continue;
            int trips = simulate(&try);
            if (trips >= 1 && trips <= UNROLL_MAX_TRIPS &&
                trips * loop->num_insns <= UNROLL_MAX_INSNS) {
                loop->trips = trips;
                return trips;
            }
        }
    }
    return 0;
}

/* the target of block `bb` in the k-th copy */
static KlrBasicBlock *map_block(SsaLoop *loop, HashMap *maps, KlrBasicBlock **headers, int k,
                                KlrBasicBlock *bb)
{
    /* a back edge goes to the next copy, the last one to the original header */
    if (bb == loop->header) {
        if (k + 1 < loop->trips) return headers[k + 1];
        return loop->header;
    }
    if (in_loop(loop, bb)) return (KlrBasicBlock *)ptr_map_get(&maps[k], bb);
    return bb;
}

/* the preheader enters `target` instead of the header */
static void retarget_preheader(SsaLoop *loop, KlrBasicBlock *target)
{
    KlrBasicBlock *pre = loop->preheader;
    KlrInsn *term = insn_last(pre);
    if (term) {
        for (int j = 0; j < term->num_opers; j++) {
            if (insn_oper_value(term, j) == (KlrValue *)loop->header) {
                set_operand_at(term, j, (KlrValue *)target);
            }
        }
    }

    int num_succs = pre->num_outedges;
    KlrBasicBlock **succs = mm_alloc(sizeof(KlrBasicBlock *) * (num_succs + 1));
    int n = 0;
    KlrEdge *edge;
    edge_out_foreach(edge, pre) {
        KlrBasicBlock *dst = edge->dst;
        if (dst == loop->header) dst = target;
        succs[n++] = dst;
    }
    klr_remove_all_out_edges(pre);
    for (int i = 0; i < n; i++) klr_link_edge(pre, succs[i]);
    mm_free(succs);
}

/*
 * Grow the existing phis of exit block `E`: each operand coming from a loop pred
 * X gains K operands, one per copy in-edge C_k[X]->E. A phi cannot grow in place
 * (its operands are a flexible array pinned by the use list), so it is rebuilt.
 */
static void grow_exit_phis(SsaLoop *loop, HashMap *maps, KlrBasicBlock *E, int K)
{
    KlrInsn *phi, *next;
    insn_foreach_safe(phi, next, E) {
        if (!klr_is_phi((KlrValue *)phi)) break;

        int n_loop = 0;
        for (int j = 0; j < phi->filled; j++) {
            if (in_loop(loop, phi->phi_preds[j])) n_loop++;
        }
        if (n_loop == 0) continue;

        int cap = phi->filled + K * n_loop;
        KlrInsn *new = klr_phi_grow(phi, cap);
        /* re-append every original operand unchanged */
        for (int j = 0; j < phi->filled; j++) {
            klr_append_phi_operand(new, insn_oper_value(phi, j), phi->phi_preds[j]);
        }
        /* then one operand per copy for each loop-pred operand */
        for (int j = 0; j < phi->filled; j++) {
            KlrBasicBlock *X = phi->phi_preds[j];
            if (!in_loop(loop, X)) continue;
            KlrValue *v = insn_oper_value(phi, j);
            for (int k = 0; k < K; k++) {
                KlrValue *mv = ptr_map_get(&maps[k], v);
                if (!mv) mv = v;
                klr_append_phi_operand(new, mv, (KlrBasicBlock *)ptr_map_get(&maps[k], X));
            }
        }
        replace_all_uses_with((KlrValue *)new, (KlrValue *)phi);
        klr_erase_insn(phi);
    }
}

/*
 * Insert a new phi in exit block `E` for a loop value `v` used directly there
 * (E's preds are all loop blocks). One operand per loop in-edge: the original
 * pred X carries v, each copy pred C_k[X] carries M_k[v]. Redirect the direct
 * uses of v in E's non-phi insns to the new phi.
 */
static void insert_exit_phi(SsaLoop *loop, HashMap *maps, KlrBasicBlock *E, KlrValue *v, int K)
{
    /*
     * de-ssa builds its own slot for the phi and ignores its target, so no local
     * is needed; the capacity is every in-edge of E (all from loop blocks)
     */
    KlrInsn *phi = klr_new_phi_head(E, v->ts, NULL, "", klr_get_nr_preds(E));
    for (int i = 0; i < loop->num_blocks; i++) {
        KlrBasicBlock *X = loop->blocks[i];
        int m = num_edges(X, E);
        if (m == 0) continue;
        for (int e = 0; e < m; e++) klr_append_phi_operand(phi, v, X);
        for (int k = 0; k < K; k++) {
            KlrValue *mv = ptr_map_get(&maps[k], v);
            if (!mv) mv = v;
            KlrBasicBlock *cx = (KlrBasicBlock *)ptr_map_get(&maps[k], X);
            for (int e = 0; e < m; e++) klr_append_phi_operand(phi, mv, cx);
        }
    }

    /* redirect the direct uses of v in E's non-phi insns (not the phi itself) */
    KlrInsn *insn;
    insn_foreach(insn, E) {
        if (klr_is_phi((KlrValue *)insn)) continue;
        for (int j = 0; j < insn->num_opers; j++) {
            if (insn_oper_value(insn, j) == v) set_operand_at(insn, j, (KlrValue *)phi);
        }
    }
}

/* fix up the exit blocks: grow existing phis and insert new ones for live-outs */
static void fix_exits(SsaLoop *loop, HashMap *maps, int K)
{
    KlrBasicBlock *bb;
    basic_block_foreach(bb, loop->fn) {
        if (in_loop(loop, bb)) continue;
        int is_exit = 0;
        KlrEdge *edge;
        edge_in_foreach(edge, bb) {
            if (in_loop(loop, edge->src)) {
                is_exit = 1;
                break;
            }
        }
        if (!is_exit) continue;

        grow_exit_phis(loop, maps, bb, K);

        /* collect the loop values used directly in bb's non-phi insns */
        KlrValue *direct[UNROLL_MAX_INSNS];
        int num_direct = 0;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (klr_is_phi((KlrValue *)insn)) continue;
            for (int j = 0; j < insn->num_opers; j++) {
                KlrValue *v = insn_oper_value(insn, j);
                if (!is_loop_val(loop, v)) continue;
                int seen = 0;
                for (int d = 0; d < num_direct; d++) {
                    if (direct[d] == v) seen = 1;
                }
                if (!seen && num_direct < UNROLL_MAX_INSNS) direct[num_direct++] = v;
            }
        }
        for (int d = 0; d < num_direct; d++) insert_exit_phi(loop, maps, bb, direct[d], K);
    }
}

/*
 * Rebuild the original header's phis: P was retargeted away and the last copy's
 * back edge C_{K-1}[L]->H was added, so H's preds are now L and C_{K-1}[L]. Each
 * phi reads its own latch value from L and the last copy's clone of it from
 * C_{K-1}[L]; the old preheader operand is dropped.
 */
static void fix_header_phis(SsaLoop *loop, HashMap *maps, int K)
{
    KlrBasicBlock *header = loop->header;
    KlrBasicBlock *latch = loop->latch;
    KlrBasicBlock *last_latch = (KlrBasicBlock *)ptr_map_get(&maps[K - 1], latch);

    KlrInsn *phi, *next;
    insn_foreach_safe(phi, next, header) {
        if (!klr_is_phi((KlrValue *)phi)) break;
        KlrValue *lv = phi_pred_value(phi, latch);
        ASSERT(lv);
        KlrValue *mlv = ptr_map_get(&maps[K - 1], lv);
        if (!mlv) mlv = lv;

        KlrInsn *new = klr_phi_grow(phi, 2);
        klr_append_phi_operand(new, lv, latch);
        klr_append_phi_operand(new, mlv, last_latch);
        replace_all_uses_with((KlrValue *)new, (KlrValue *)phi);
        klr_erase_insn(phi);
    }
}

/* peel the loop K times before the header */
static void peel(SsaLoop *loop)
{
    int K = loop->trips;
    HashMap *maps = mm_alloc(sizeof(HashMap) * K);
    KlrBasicBlock **headers = mm_alloc(sizeof(KlrBasicBlock *) * K);

    /* A: create the clone blocks before the header, in function order */
    for (int k = 0; k < K; k++) {
        hashmap_init(&maps[k], _ptr_equal_);
        for (int i = 0; i < loop->num_blocks; i++) {
            KlrBasicBlock *bb = loop->blocks[i];
            KlrBasicBlock *copy = klr_add_block_before(loop->header, bb->name);
            ptr_map_put(&maps[k], bb, copy);
            if (bb == loop->header) headers[k] = copy;
        }
    }

    /*
     * B: clone the insns (operands unset). Non-phis are appended in order first
     * (so the clone ends with its terminator), then phis are inserted at head.
     */
    for (int k = 0; k < K; k++) {
        for (int i = 0; i < loop->num_blocks; i++) {
            KlrBasicBlock *bb = loop->blocks[i];
            KlrBasicBlock *copy = (KlrBasicBlock *)ptr_map_get(&maps[k], bb);
            KlrBuilder bldr;
            klr_builder_end(&bldr, copy);
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                if (klr_is_phi((KlrValue *)insn)) continue;
                KlrInsn *clone = klr_build_clone(&bldr, insn, insn->ts);
                clone->flags &= ~(KLR_INSN_FLAGS_DEAD | KLR_INSN_FLAGS_VISITED);
                clone->flags |= KLR_INSN_FLAGS_INLINED;
                ptr_map_put(&maps[k], insn, clone);
            }
            insn_foreach(insn, bb) {
                if (!klr_is_phi((KlrValue *)insn)) break;
                /*
                 * a clone header has a single pred (P for copy 0, the previous
                 * copy's latch for k>0); other blocks keep their pred count
                 */
                int cap = insn->filled;
                if (bb == loop->header) cap = 1;
                KlrInsn *clone = klr_clone_phi_head(copy, insn, cap);
                clone->flags |= KLR_INSN_FLAGS_INLINED;
                ptr_map_put(&maps[k], insn, clone);
            }
        }
    }

    /* C: wire the clone edges, then retarget the preheader to the first copy */
    for (int k = 0; k < K; k++) {
        for (int i = 0; i < loop->num_blocks; i++) {
            KlrBasicBlock *bb = loop->blocks[i];
            KlrBasicBlock *copy = (KlrBasicBlock *)ptr_map_get(&maps[k], bb);
            KlrEdge *edge;
            edge_out_foreach(edge, bb) {
                klr_link_edge(copy, map_block(loop, maps, headers, k, edge->dst));
            }
        }
    }
    retarget_preheader(loop, headers[0]);

    /* D: set the non-phi clone operands */
    for (int k = 0; k < K; k++) {
        for (int i = 0; i < loop->num_blocks; i++) {
            KlrBasicBlock *bb = loop->blocks[i];
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                if (klr_is_phi((KlrValue *)insn)) continue;
                KlrInsn *clone = ptr_map_get(&maps[k], insn);
                for (int j = 0; j < insn->num_opers; j++) {
                    KlrValue *val = insn_oper_value(insn, j);
                    KlrValue *mapped = val;
                    if (val && klr_is_block(val)) {
                        mapped =
                            (KlrValue *)map_block(loop, maps, headers, k, (KlrBasicBlock *)val);
                    } else if (val) {
                        KlrValue *v = ptr_map_get(&maps[k], val);
                        if (v) mapped = v;
                    }
                    klr_init_clone_oper(clone, insn, j, mapped);
                }
            }
        }
    }

    /*
     * E: fill the clone phis. A clone header has one operand: copy 0 reads the
     * init from P, copy k>0 reads the PREVIOUS copy's latch value (the back edge
     * enters from C_{k-1}[L]). Other blocks map every pred into the same copy.
     */
    for (int k = 0; k < K; k++) {
        for (int i = 0; i < loop->num_blocks; i++) {
            KlrBasicBlock *bb = loop->blocks[i];
            KlrInsn *insn;
            insn_foreach(insn, bb) {
                if (!klr_is_phi((KlrValue *)insn)) break;
                KlrInsn *clone = ptr_map_get(&maps[k], insn);
                if (bb == loop->header) {
                    if (k == 0) {
                        KlrValue *iv = phi_pred_value(insn, loop->preheader);
                        klr_append_phi_operand(clone, iv, loop->preheader);
                    } else {
                        KlrValue *lv = phi_pred_value(insn, loop->latch);
                        KlrBasicBlock *mp = (KlrBasicBlock *)ptr_map_get(&maps[k - 1], loop->latch);
                        KlrValue *mv = ptr_map_get(&maps[k - 1], lv);
                        if (!mv) mv = lv;
                        klr_append_phi_operand(clone, mv, mp);
                    }
                } else {
                    for (int j = 0; j < insn->filled; j++) {
                        KlrBasicBlock *pj = insn->phi_preds[j];
                        KlrValue *vj = insn_oper_value(insn, j);
                        KlrBasicBlock *mp = (KlrBasicBlock *)ptr_map_get(&maps[k], pj);
                        KlrValue *mv = ptr_map_get(&maps[k], vj);
                        if (!mv) mv = vj;
                        klr_append_phi_operand(clone, mv, mp);
                    }
                }
            }
        }
    }

    /* F: fix the exit-block phis (grow existing, insert for direct live-outs) */
    fix_exits(loop, maps, K);

    /* G: rebuild the original header phis for the new preds */
    fix_header_phis(loop, maps, K);

    /* H: mark the header so it is not unrolled again */
    loop->header->unrolled = 1;
    for (int k = 0; k < K; k++) headers[k]->unrolled = 1;

    for (int k = 0; k < K; k++) ptr_map_fini(&maps[k]);
    mm_free(maps);
    mm_free(headers);
}

/* unroll one loop of `fn`; rebuilds the domtree as the CFG changes */
static int unroll_one(KlrFunc *fn)
{
    klr_func_build_domtree(fn);
    KlrDomTree *kdt = fn->domtree;

    int changed = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        if (bb == fn->sbb || bb == fn->ebb || !klr_reachable(kdt, bb) || bb->unrolled) continue;
        if (!klr_is_loop_header(kdt, bb)) continue;

        SsaLoop loop;
        memset(&loop, 0, sizeof(loop));
        loop.fn = fn;

        KlrLoop base;
        klr_find_loop(&base, kdt, bb);
        loop.kdt = base.kdt;
        loop.header = base.header;
        loop.in_loop = base.in_loop;
        loop.preheader = base.preheader;

        if (recognize(&loop)) {
            peel(&loop);
            changed = 1;
        }
        if (loop.blocks) mm_free(loop.blocks);
        klr_loop_fini(&base);
        if (changed) break; /* the CFG changed, the tree is stale */
    }

    klr_func_free_domtree(fn);
    return changed;
}

static int unroll_func(KlrFunc *fn)
{
    int count = 0;
    while (count < UNROLL_MAX_PER_FUNC && unroll_one(fn)) count++;
    return count;
}

int kl_unroll_ssa(KlrModule *m)
{
    if (!m || m->errors > 0) return 0;

    int count = 0;
    KlrFunc *fn;
    func_foreach(fn, m) {
        if (fn) count += unroll_func(fn);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        func_foreach(fn, kls) {
            count += unroll_func(fn);
        }
    }
    return count;
}

#ifdef __cplusplus
}
#endif
