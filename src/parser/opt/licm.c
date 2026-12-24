/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Loop-invariant code motion on the SSA IR.
 *
 * A loop is the natural loop of a header H (as in unroll.c): the latches are
 * the preds of H dominated by H, the body is H plus the blocks reaching a
 * latch without passing H. The loops are processed from the outermost one, so
 * that an instruction invariant in an outer loop is hoisted straight to its
 * preheader, as far up as its operands are defined, and an instruction which
 * is invariant in an inner loop only is hoisted when that loop is processed.
 *
 * An operator on numbers which is pure and cannot trap (the ones GVN numbers)
 * whose operands are all loop-invariant is moved to the preheader of the
 * loop: the block dominating H which is its only pred outside of the loop
 * when it ends with 'jmp H', otherwise a new block inserted on that edge. A
 * loop entered by several blocks from outside is left as it is.
 *
 * An operand is loop-invariant when it is a constant, a parameter or a symbol,
 * an immutable local (`let`) defined outside of the loop, or a value defined
 * outside of the loop: by a block outside of it, or hoisted before.
 *
 * The body is walked in the order of the dominator tree, so an instruction is
 * visited after the ones defining its operands, and the hoisted instructions
 * keep their order in the preheader. Their uses stay dominated, as the
 * preheader dominates the header, which dominates the loop.
 */

#include "cmd.h"
#include "domtree.h"
#include "log.h"
#include "mm.h"
#include "opt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _Loop {
    KlrDomTree *kdt;
    KlrBasicBlock *header;
    /* dom index -> in the loop */
    char *in_loop;
} Loop;

static int in_loop(Loop *loop, KlrBasicBlock *bb) { return loop->in_loop[bb->dom_index]; }

/* the natural loop of `header` */
static void find_loop(Loop *loop, KlrDomTree *kdt, KlrBasicBlock *header)
{
    loop->kdt = kdt;
    loop->header = header;
    loop->in_loop = mm_alloc(kdt->num_blocks);

    /*
     * a block is marked when pushed, so it is pushed at most once; the header
     * itself is never pushed: a block outside of the loop must not be reached
     * through its in-edges
     */
    KlrBasicBlock **stack = mm_alloc(sizeof(KlrBasicBlock *) * kdt->num_blocks);
    int top = 0;
    loop->in_loop[header->dom_index] = 1;
    KlrEdge *edge;
    edge_in_foreach(edge, header) {
        KlrBasicBlock *src = edge->src;
        if (!klr_reachable(kdt, src) || !klr_dominates(kdt, header, src)) continue;
        if (loop->in_loop[src->dom_index]) continue;
        loop->in_loop[src->dom_index] = 1;
        stack[top++] = src;
    }

    while (top > 0) {
        KlrBasicBlock *bb = stack[--top];
        edge_in_foreach(edge, bb) {
            KlrBasicBlock *src = edge->src;
            if (!klr_reachable(kdt, src) || loop->in_loop[src->dom_index]) continue;
            loop->in_loop[src->dom_index] = 1;
            stack[top++] = src;
        }
    }
    mm_free(stack);
}

static void free_loop(Loop *loop) { mm_free(loop->in_loop); }

/* a reachable block which is the destination of a back edge */
static int is_loop_header(KlrDomTree *kdt, KlrBasicBlock *bb)
{
    if (!klr_reachable(kdt, bb)) return 0;
    KlrEdge *edge;
    edge_in_foreach(edge, bb) {
        if (klr_reachable(kdt, edge->src) && klr_dominates(kdt, bb, edge->src)) return 1;
    }
    return 0;
}

/*
 * The blocks of the loop, the header first and every block after the one it is
 * dominated by: the header dominates the loop, so the tree of the header
 * covers it.
 */
static void push_blocks(Loop *loop, int id, KlrBasicBlock **blocks, int *num_blocks)
{
    DomTree *dt = &loop->kdt->dt;
    blocks[(*num_blocks)++] = loop->kdt->blocks[id];
    int *children = dom_children(dt, id);
    for (int i = 0; i < dom_num_children(dt, id); i++) {
        if (loop->in_loop[children[i]]) push_blocks(loop, children[i], blocks, num_blocks);
    }
}

/*
 * Insert a block on the edge `pred -> header`, which enters the header once
 * per entry of the loop: the preheader.
 */
static KlrBasicBlock *split_edge(KlrBasicBlock *pred, KlrBasicBlock *header)
{
    KlrBasicBlock *pre = klr_add_block(pred, "preheader");

    /* the terminator of pred jumps to the preheader instead */
    if (pred->num_insns > 0) {
        KlrInsn *term = insn_last(pred);
        for (int i = 0; i < term->num_opers; i++) {
            if (insn_oper_value(term, i) == (KlrValue *)header) {
                set_operand_at(term, i, (KlrValue *)pre);
            }
        }
    }

    /* retarget the edge in place, to keep the order of the out-edges of pred */
    KlrEdge *edge = klr_find_edge(pred, header);
    ASSERT(edge);
    list_remove(&edge->in_link);
    --header->num_inedges;
    edge->dst = pre;
    list_push_back(&pre->in_edges, &edge->in_link);
    ++pre->num_inedges;

    KlrBuilder bldr;
    klr_builder_head(&bldr, pre);
    klr_build_jmp(&bldr, header);

    /* the operands of the phis of the header coming from pred come from the preheader now */
    KlrInsn *phi;
    insn_foreach(phi, header) {
        if (phi->code != OP_IR_PHI) break;
        for (int i = 0; i < phi->filled; i++) {
            if (phi->phi_preds[i] == pred) phi->phi_preds[i] = pre;
        }
    }

    log_info("[licm] %s is the preheader of %s", klr_block_name(pre), klr_block_name(header));
    return pre;
}

static int is_number_type(TypeSpec *ts)
{
    return ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16 ||
           ts->kind == TYPE_BOOL;
}

/*
 * A binary operator or a comparison on numbers: pure and unable to trap, so
 * it may be executed before the loop is entered. A division or a shift is
 * left out, it may trap.
 */
static int is_pure_number_op(KlrInsn *insn)
{
    if (insn->num_opers != 2) return 0;
    if (!is_number_type(insn_oper_value(insn, 0)->ts) ||
        !is_number_type(insn_oper_value(insn, 1)->ts))
        return 0;

    switch (insn->code) {
        case OP_BINARY_ADD:
        case OP_BINARY_SUB:
        case OP_BINARY_MUL:
        case OP_BINARY_AND:
        case OP_BINARY_OR:
        case OP_BINARY_XOR:
        case OP_BINARY_EQ:
        case OP_BINARY_NE:
        case OP_BINARY_LT:
        case OP_BINARY_LE:
        case OP_BINARY_GT:
        case OP_BINARY_GE:
            return 1;
        default:
            return 0;
    }
}

/* Is the operand the same value at every iteration of the loop? */
static int invariant_operand(Loop *loop, KlrValue *val)
{
    if (!klr_is_insn(val)) return 1;

    KlrInsn *def = (KlrInsn *)val;
    if (klr_is_local(val)) {
        /*
         * a `let` keeps the value given to it before the loop, a `var` may be
         * written in the loop
         */
        return (def->flags & KLR_INSN_FLAGS_CONST) && !in_loop(loop, def->bb);
    }
    return !in_loop(loop, def->bb);
}

/* Move `insn` to the preheader, before its terminator */
static void hoist(KlrInsn *insn, KlrBasicBlock *pre, KlrInsn *term)
{
    KlrBasicBlock *bb = insn->bb;
    list_remove(&insn->bb_link);
    --bb->num_insns;
    list_add_before(&term->bb_link, &insn->bb_link);
    insn->bb = pre;
    ++pre->num_insns;
}

/* the only pred of the header outside of the loop, NULL if there are several */
static KlrBasicBlock *outside_pred(Loop *loop)
{
    KlrDomTree *kdt = loop->kdt;
    KlrBasicBlock *pred = NULL;
    KlrEdge *edge;
    edge_in_foreach(edge, loop->header) {
        KlrBasicBlock *src = edge->src;
        if (!klr_reachable(kdt, src) || in_loop(loop, src)) continue;
        if (pred) return NULL;
        pred = src;
    }
    return pred;
}

/*
 * Hoist the invariant instructions of the loop of `header` into its preheader. A
 * preheader is inserted on the edge entering the loop only when there is
 * something to hoist and no block to hoist to; the domtree is rebuilt then, as
 * the dom indices the loop was built with are stale for the next loop.
 */
static int licm_loop(KlrFunc *fn, KlrBasicBlock *header)
{
    Loop loop;
    find_loop(&loop, fn->domtree, header);

    KlrBasicBlock *pre = outside_pred(&loop);
    if (!pre) {
        free_loop(&loop);
        return 0;
    }

    KlrBasicBlock **blocks = mm_alloc(sizeof(KlrBasicBlock *) * loop.kdt->num_blocks);
    int num_blocks = 0;
    push_blocks(&loop, header->dom_index, blocks, &num_blocks);

    int num_insns = 0;
    for (int i = 0; i < num_blocks; i++) num_insns += blocks[i]->num_insns;
    /*
     * the hoisted instructions, in their order in the preheader; an operand
     * defined by one of them is invariant, although it was in the loop
     */
    KlrInsn **hoisted_insns = mm_alloc(sizeof(KlrInsn *) * (num_insns + 1));
    int num_hoisted = 0;

    /* the terminator of the preheader, known once there is something to hoist */
    KlrInsn *term = NULL;
    int split = 0;

    for (int i = 0; i < num_blocks; i++) {
        KlrInsn *insn, *next;
        insn_foreach_safe(insn, next, blocks[i]) {
            if (!is_pure_number_op(insn)) continue;
            int invariant = 1;
            for (int k = 0; k < insn->num_opers; k++) {
                KlrValue *val = insn_oper_value(insn, k);
                if (klr_is_insn(val)) {
                    int hoisted_def = 0;
                    for (int j = 0; j < num_hoisted; j++) {
                        if (hoisted_insns[j] == (KlrInsn *)val) {
                            hoisted_def = 1;
                            break;
                        }
                    }
                    if (hoisted_def) continue;
                }
                if (!invariant_operand(&loop, val)) {
                    invariant = 0;
                    break;
                }
            }
            if (!invariant) continue;

            if (!term) {
                if (pre == fn->sbb || pre->num_outedges != 1) {
                    pre = split_edge(pre, header);
                    split = 1;
                }
                term = insn_last(pre);
                ASSERT(term->code == OP_JMP);
            }

            log_info("[licm] %s is hoisted to %s", klr_value_name((KlrValue *)insn),
                     klr_block_name(pre));
            hoist(insn, pre, term);
            hoisted_insns[num_hoisted++] = insn;
        }
    }

    if (split) klr_func_build_domtree(fn);

    mm_free(hoisted_insns);
    mm_free(blocks);
    free_loop(&loop);
    return num_hoisted;
}

int klr_licm_pass(KlrFunc *fn)
{
    log_info("[licm] on func '%%%s'", fn->name);

    klr_func_build_domtree(fn);
    KlrDomTree *kdt = fn->domtree;

    KlrBasicBlock **headers = mm_alloc(sizeof(KlrBasicBlock *) * kdt->num_blocks);
    int num_headers = 0;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        if (is_loop_header(kdt, bb)) headers[num_headers++] = bb;
    }

    /* outermost first: a loop nested in another one has a deeper header */
    DomTree *dt = &kdt->dt;
    for (int i = 1; i < num_headers; i++) {
        KlrBasicBlock *header = headers[i];
        int depth = dt->depth[header->dom_index];
        int j = i;
        while (j > 0 && dt->depth[headers[j - 1]->dom_index] > depth) {
            headers[j] = headers[j - 1];
            j--;
        }
        headers[j] = header;
    }

    int hoisted = 0;
    for (int i = 0; i < num_headers; i++) {
        hoisted += licm_loop(fn, headers[i]);
    }

    mm_free(headers);
    klr_func_free_domtree(fn);

    log_info("[licm] '%s': %d instruction(s) hoisted", fn->name, hoisted);
    return hoisted;
}

void kl_do_licm(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    KlrFunc *fn;
    func_foreach(fn, m) {
        klr_licm_pass(fn);
        if (dump_ssa_enabled()) {
            fprintf(stdout, "--- IR Dump After licm [@%s] ---\n", fn->name);
            klr_print_func(fn, stdout);
        }
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            klr_licm_pass(fn);
            if (dump_ssa_enabled()) {
                fprintf(stdout, "--- IR Dump After licm [@%s::%s] ---\n", kls->name, fn->name);
                klr_print_func(fn, stdout);
            }
        }
    }
}

#ifdef __cplusplus
}
#endif
