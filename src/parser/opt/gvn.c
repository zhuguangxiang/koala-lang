/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Global value numbering on the SSA IR: the adapter from a KlrFunc to the
 * IR independent GvnFunc of common/gvn.h, which numbers the values (the
 * optimistic RPO algorithm, gvn_rpo.c) and tells which instructions compute
 * the value of an earlier, dominating instruction.
 *
 * The mapping of a KLR function:
 *   - the blocks are `sbb`, the blocks of the function and `ebb`, in this
 *     order; `sbb` is the entry and carries no KLR instruction;
 *   - every instruction of a block gets an id, in program order, the PHIs
 *     first (as KLR keeps them); a terminator, a move, a local, a call, a
 *     load, an operator on a non-number type (a method call) ... is OPAQUE;
 *   - the k-th argument of a PHI is the operand of its k-th in-edge, in the
 *     order of the edge array (two in-edges of one predecessor are matched
 *     with its two operands in order);
 *   - a constant, a parameter or a symbol (a function or a class value) used
 *     as an operand is a pseudo instruction at the head of `sbb`, one per
 *     value. It is never a GVN_CONST: the library folds constants with the
 *     semantics of a signed int64 only (an unsigned comparison, a narrower
 *     integer or an overflow would fold to a wrong value), so the folding is
 *     left to the SCCP pass and GVN only merges equal expressions. A parameter
 *     is a GVN_PARAM, everything else a GVN_OPAQUE, which is congruent to
 *     itself only.
 *
 * The binary operators and the comparisons on numbers (int, uint, float,
 * bfloat16, bool) are numbered: they are pure and compute the same value for
 * the same operands. A division, a modulo or a shift is not: the library
 * would fold it with the semantics of a signed int64 only, which is wrong
 * for a division by zero (a trap) or a shift count out of range, so it is
 * OPAQUE. An operator on any other type is a method call of the type, which
 * may have side effects, so it is OPAQUE too.
 *
 * `replace[i]` of the library names the kept instruction of the same value,
 * which dominates `i` (or is a parameter, which the entry block defines), so
 * every replaced instruction is rewritten with replace_all_uses_with, and the
 * dead instructions are erased by the following dce pass.
 */

#include "gvn.h"
#include "cmd.h"
#include "hashmap.h"
#include "log.h"
#include "mm.h"
#include "opt.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

/* a pointer (a block, a value) to its number */
typedef struct _GvnIdEntry {
    HashMapEntry hnode;
    void *key;
    int id;
} GvnIdEntry;

static int _gvn_id_equal_(void *a, void *b)
{
    return ((GvnIdEntry *)a)->key == ((GvnIdEntry *)b)->key;
}

static int gvn_id_get(HashMap *map, void *key)
{
    GvnIdEntry probe = { .key = key };
    hashmap_entry_init(&probe, mem_hash(&key, sizeof(void *)));
    GvnIdEntry *e = hashmap_get(map, &probe);
    return e ? e->id : -1;
}

static void gvn_id_put(HashMap *map, void *key, int id)
{
    GvnIdEntry *e = mm_alloc_obj(e);
    hashmap_entry_init(e, mem_hash(&key, sizeof(void *)));
    e->key = key;
    e->id = id;
    hashmap_put_only(map, e);
}

static void _gvn_id_free_(void *entry, void *arg)
{
    UNUSED(arg);
    mm_free(entry);
}

typedef struct _GvnCtx {
    KlrFunc *fn;
    /* KlrBasicBlock * -> block number */
    HashMap block_ids;
    /* KlrValue * -> instruction number */
    HashMap val_ids;
    /* instruction number -> the value it defines; a pseudo instruction is its value itself */
    KlrValue **vals;
    GvnInsn *insns;
    /* operand numbers of all instructions */
    int *args;
    int num_vals;
} GvnCtx;

/*
 * The number of the pseudo instruction of `val`, a constant, a parameter or a
 * symbol: created on its first use. An instruction is not a pseudo instruction.
 */
static int intern_pseudo(GvnCtx *ctx, KlrValue *val)
{
    ASSERT(!klr_is_insn(val));
    int id = gvn_id_get(&ctx->val_ids, val);
    if (id >= 0) return id;

    id = ctx->num_vals++;
    gvn_id_put(&ctx->val_ids, val, id);
    ctx->vals[id] = val;
    GvnInsn *insn = &ctx->insns[id];
    insn->op = klr_is_param(val) ? GVN_PARAM : GVN_OPAQUE;
    /* the index of a parameter only has to tell the parameters apart */
    insn->imm = klr_is_param(val) ? id : 0;
    insn->num_args = 0;
    insn->args = NULL;
    return id;
}

static int is_number_type(TypeSpec *ts)
{
    return ts->kind == TYPE_INT || ts->kind == TYPE_FLOAT || ts->kind == TYPE_BFLOAT16 ||
           ts->kind == TYPE_BOOL;
}

/* An operator or a comparison on numbers is numbered, with its GVN operator */
static int numberable_op(KlrInsn *insn, GvnOp *op)
{
    if (insn->num_opers != 2) return 0;
    if (!is_number_type(insn_oper_value(insn, 0)->ts) ||
        !is_number_type(insn_oper_value(insn, 1)->ts))
        return 0;

    switch (insn->code) {
        case OP_BINARY_ADD:
            *op = GVN_ADD;
            return 1;
        case OP_BINARY_SUB:
            *op = GVN_SUB;
            return 1;
        case OP_BINARY_MUL:
            *op = GVN_MUL;
            return 1;
        case OP_BINARY_AND:
            *op = GVN_AND;
            return 1;
        case OP_BINARY_OR:
            *op = GVN_OR;
            return 1;
        case OP_BINARY_XOR:
            *op = GVN_XOR;
            return 1;
        case OP_BINARY_EQ:
            *op = GVN_EQ;
            return 1;
        case OP_BINARY_NE:
            *op = GVN_NE;
            return 1;
        case OP_BINARY_LT:
            *op = GVN_LT;
            return 1;
        case OP_BINARY_LE:
            *op = GVN_LE;
            return 1;
        case OP_BINARY_GT:
            *op = GVN_GT;
            return 1;
        case OP_BINARY_GE:
            *op = GVN_GE;
            return 1;
        default:
            return 0;
    }
}

/* The number of the pseudo instruction of an operand that is not an instruction */
static void intern_operands(GvnCtx *ctx, KlrInsn *insn, int num_opers)
{
    for (int i = 0; i < num_opers; i++) {
        KlrValue *val = insn_oper_value(insn, i);
        if (!klr_is_insn(val)) intern_pseudo(ctx, val);
    }
}

/* The instruction number of an operand, -1 if it has none */
static int operand_id(GvnCtx *ctx, KlrValue *val) { return gvn_id_get(&ctx->val_ids, val); }

int klr_gvn_pass(KlrFunc *fn)
{
    log_info("[gvn] on func '%%%s'", fn->name);

    /* the number of instructions, and of edges */
    int num_insns = 0;
    int num_edges = fn->sbb->num_outedges + fn->ebb->num_outedges;
    int num_blocks = 2;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        num_blocks++;
        num_insns += bb->num_insns;
        num_edges += bb->num_outedges;
    }

    GvnCtx ctx = { .fn = fn };
    hashmap_init(&ctx.block_ids, _gvn_id_equal_);
    hashmap_init(&ctx.val_ids, _gvn_id_equal_);
    /* room for the pseudo instructions, grown below if there are more */
    int cap_vals = num_insns + 32;
    ctx.vals = mm_alloc(sizeof(KlrValue *) * cap_vals);
    ctx.insns = mm_alloc(sizeof(GvnInsn) * cap_vals);

    /* block numbers: sbb, the blocks of the function, ebb */
    gvn_id_put(&ctx.block_ids, fn->sbb, 0);
    int id = 1;
    basic_block_foreach(bb, fn) {
        gvn_id_put(&ctx.block_ids, bb, id++);
    }
    gvn_id_put(&ctx.block_ids, fn->ebb, id);

    /* the pseudo instructions, then the numbers of the instructions */
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            GvnOp op;
            if (klr_is_phi((KlrValue *)insn)) {
                intern_operands(&ctx, insn, insn->filled);
            } else if (numberable_op(insn, &op)) {
                intern_operands(&ctx, insn, 2);
            }
        }
    }

    int num_pseudo = ctx.num_vals;
    int total = num_pseudo + num_insns;
    if (total > cap_vals) {
        cap_vals = total;
        ctx.vals = mm_realloc(ctx.vals, sizeof(KlrValue *) * cap_vals);
        ctx.insns = mm_realloc(ctx.insns, sizeof(GvnInsn) * cap_vals);
    }

    int num_args = 0;
    id = num_pseudo;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            gvn_id_put(&ctx.val_ids, insn, id);
            ctx.vals[id] = (KlrValue *)insn;
            id++;
            num_args += insn->num_opers;
        }
    }
    ctx.args = mm_alloc(sizeof(int) * (num_args + 1));
    int args_used = 0;

    /*
     * The edges, in the order of the in-edges of their destination block: the
     * library numbers the in-edges of a block in this order, and the operands
     * of a PHI are matched with them below in the very same order.
     */
    int *edges = mm_alloc(sizeof(int) * 2 * (num_edges + 1));
    int ne = 0;
    int *block_start = mm_alloc(sizeof(int) * (num_blocks + 1));
    block_start[0] = 0;
    block_start[1] = num_pseudo;
    KlrEdge *edge;
    edge_in_foreach(edge, fn->sbb) {
        edges[2 * ne] = gvn_id_get(&ctx.block_ids, edge->src);
        edges[2 * ne + 1] = 0;
        ne++;
    }

    int bid = 1;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            GvnInsn *g = &ctx.insns[operand_id(&ctx, (KlrValue *)insn)];
            g->op = GVN_OPAQUE;
            g->imm = 0;
            g->num_args = 0;
            g->args = NULL;

            GvnOp op;
            if (klr_is_phi((KlrValue *)insn)) {
                /* the operands in the order of the in-edges, see the file header */
                int num_preds = bb->num_inedges;
                if (insn->filled != num_preds || num_preds == 0) continue;
                int *args = ctx.args + args_used;
                int used[num_preds];
                memset(used, 0, sizeof(used));
                int complete = 1;
                int k = 0;
                KlrEdge *in_edge;
                edge_in_foreach(in_edge, bb) {
                    int j = -1;
                    for (int i = 0; i < num_preds; i++) {
                        if (!used[i] && insn->phi_preds[i] == in_edge->src) {
                            j = i;
                            break;
                        }
                    }
                    if (j < 0) {
                        complete = 0;
                        break;
                    }
                    used[j] = 1;
                    args[k++] = operand_id(&ctx, insn_oper_value(insn, j));
                }
                if (!complete || k != num_preds) continue;
                g->op = GVN_PHI;
                g->num_args = num_preds;
                g->args = args;
                args_used += num_preds;
            } else if (numberable_op(insn, &op)) {
                int a = operand_id(&ctx, insn_oper_value(insn, 0));
                int c = operand_id(&ctx, insn_oper_value(insn, 1));
                if (a < 0 || c < 0) continue;
                g->op = op;
                g->num_args = 2;
                g->args = ctx.args + args_used;
                g->args[0] = a;
                g->args[1] = c;
                args_used += 2;
            }
        }
        block_start[bid + 1] = block_start[bid] + bb->num_insns;

        edge_in_foreach(edge, bb) {
            edges[2 * ne] = gvn_id_get(&ctx.block_ids, edge->src);
            edges[2 * ne + 1] = bid;
            ne++;
        }
        bid++;
    }
    edge_in_foreach(edge, fn->ebb) {
        edges[2 * ne] = gvn_id_get(&ctx.block_ids, edge->src);
        edges[2 * ne + 1] = bid;
        ne++;
    }
    block_start[num_blocks] = block_start[num_blocks - 1];
    ASSERT(bid == num_blocks - 1);
    ASSERT(ne == num_edges);
    ASSERT(args_used <= num_args);
    UNUSED(num_args);

    GvnFunc gfn = {
        .num_blocks = num_blocks,
        .entry = 0,
        .num_edges = ne,
        .edges = edges,
        .num_insns = total,
        .insns = ctx.insns,
        .block_start = block_start,
    };

    int *replace = mm_alloc(sizeof(int) * (total + 1));
    int num_replaced = gvn_rpo(&gfn, replace);

    /* rewrite the uses of a replaced instruction with its leader */
    int rewritten = 0;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            id = operand_id(&ctx, (KlrValue *)insn);
            if (replace[id] == id) continue;
            KlrValue *leader = ctx.vals[replace[id]];
            log_info("[gvn] %s is replaced by %s", klr_value_name((KlrValue *)insn),
                     klr_value_name(leader));
            replace_all_uses_with(leader, (KlrValue *)insn);
            rewritten++;
        }
    }
    ASSERT(rewritten == num_replaced);

    mm_free(replace);
    mm_free(edges);
    mm_free(block_start);
    mm_free(ctx.args);
    mm_free(ctx.insns);
    mm_free(ctx.vals);
    hashmap_fini(&ctx.val_ids, _gvn_id_free_, NULL);
    hashmap_fini(&ctx.block_ids, _gvn_id_free_, NULL);

    log_info("[gvn] '%s': %d instruction(s) replaced", fn->name, rewritten);

    klr_dce_pass(fn, NULL);
    return rewritten;
}

/* returns the number of instructions the pass replaced */
int kl_do_gvn(KlrModule *m)
{
    if (!m || m->errors > 0) return 0;

    int replaced = 0;

    KlrFunc *fn;
    func_foreach(fn, m) {
        replaced += klr_gvn_pass(fn);
        if (dump_ssa_enabled()) {
            fprintf(stdout, "--- IR Dump After gvn [@%s] ---\n", fn->name);
            klr_print_func(fn, stdout);
        }
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        KlrFunc *fn;
        func_foreach(fn, kls) {
            replaced += klr_gvn_pass(fn);
            if (dump_ssa_enabled()) {
                fprintf(stdout, "--- IR Dump After gvn [@%s::%s] ---\n", kls->name, fn->name);
                klr_print_func(fn, stdout);
            }
        }
    }

    return replaced;
}

#ifdef __cplusplus
}
#endif
