/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Consistency checks of the IR of a function, run between the passes of the
 * SSA line (kl_ssa_pipeline) in debug builds only: NDEBUG drops them, as ASSERT.
 *
 * They catch what a pass can get wrong on the IR, the ones met so far being a
 * phi keeping a cleared operand after one of its incoming edges was dropped
 * and a value erased while other instructions still read it:
 *   - every block is reachable, ends with a terminator jumping to its
 *     successors, and its edges are linked at both ends and counted;
 *   - a phi is at the head of its block and has one operand per in-edge, for
 *     the source of that edge;
 *   - the uses of an instruction are recorded once per operand reading it, and
 *     a read is dominated by its definition, on the edge of a phi.
 *
 * The dominator tree built here is local: it sets the dom indices of the
 * blocks, stale for a tree built before.
 */

#include <stdarg.h>
#include <stdio.h>
#include "domtree.h"
#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef NDEBUG

int klr_verify_func(KlrFunc *fn)
{
    UNUSED(fn);
    return 0;
}

void kl_verify(KlrModule *m, const char *stage)
{
    UNUSED(m);
    UNUSED(stage);
}

#else

static int verify_error(KlrFunc *fn, KlrBasicBlock *bb, const char *fmt, ...)
{
    fprintf(stderr, "[verify] @%s", fn->name);
    if (bb) fprintf(stderr, " %s", klr_block_name(bb));
    fprintf(stderr, ": ");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    return 1;
}

static int in_list(List *list, List *entry)
{
    for (List *it = list->next; it != list; it = it->next) {
        if (it == entry) return 1;
    }
    return 0;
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

/* Is `def` before `insn` in their block? */
static int precedes(KlrInsn *def, KlrInsn *insn, KlrBasicBlock *bb)
{
    KlrInsn *cur;
    insn_foreach(cur, bb) {
        if (cur == def) return 1;
        if (cur == insn) return 0;
    }
    return 0;
}

/* Does `use` point back to the operand it records? */
static int use_points_back(KlrUse *use)
{
    if (!use->insn || &use->oper->use != use) return 0;
    ptrdiff_t index = use->oper - use->insn->opers;
    return index >= 0 && index < use->insn->num_opers;
}

int klr_verify_func(KlrFunc *fn)
{
    int errors = 0;

    /*
     * The structure comes first: the dominator tree is built from the edges
     * and their counts, which must be right.
     */
    int num_edges_total = fn->sbb->num_outedges + fn->ebb->num_outedges;
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) num_edges_total += bb->num_outedges;
    int n = 0;
    KlrEdge *edge_all;
    list_foreach(edge_all, link, &fn->edge_list) n++;
    if (n != num_edges_total) {
        errors +=
            verify_error(fn, NULL, "%d edges, the blocks have %d out-edges", n, num_edges_total);
    }

    basic_block_foreach(bb, fn) {
        n = 0;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (insn->bb != bb) {
                errors += verify_error(fn, bb, "%s is also in %s", klr_value_name((KlrValue *)insn),
                                       klr_block_name(insn->bb));
            }
            n++;
        }
        if (n != bb->num_insns) {
            errors += verify_error(fn, bb, "%d instructions, counted %d", n, bb->num_insns);
        }

        n = 0;
        KlrEdge *edge;
        edge_in_foreach(edge, bb) {
            if (edge->dst != bb) {
                errors += verify_error(fn, bb, "an in-edge goes to %s", klr_block_name(edge->dst));
            } else if (!in_list(&edge->src->out_edges, &edge->out_link)) {
                errors += verify_error(fn, bb, "the edge from %s is not an out-edge of it",
                                       klr_block_name(edge->src));
            }
            n++;
        }
        if (n != bb->num_inedges) {
            errors += verify_error(fn, bb, "%d in-edges, counted %d", n, bb->num_inedges);
        }

        n = 0;
        edge_out_foreach(edge, bb) {
            if (edge->src != bb) {
                errors +=
                    verify_error(fn, bb, "an out-edge comes from %s", klr_block_name(edge->src));
            } else if (!in_list(&edge->dst->in_edges, &edge->in_link)) {
                errors += verify_error(fn, bb, "the edge to %s is not an in-edge of it",
                                       klr_block_name(edge->dst));
            }
            n++;
        }
        if (n != bb->num_outedges) {
            errors += verify_error(fn, bb, "%d out-edges, counted %d", n, bb->num_outedges);
        }

        /* a method without a body (@native) ends with 'unreachable', not a jump or a return */
        KlrInsn *term = insn_last(bb);
        if (!term || (!insn_is_terminator(term) && !insn_is(term, OP_UNREACHABLE))) {
            errors += verify_error(fn, bb, "does not end with a terminator");
        } else if (term->code == OP_JMP) {
            KlrBasicBlock *dst = insn_oper_value_as_bb(term, 0);
            if (!num_edges(bb, dst)) {
                errors += verify_error(fn, bb, "jumps to %s, which is not a successor",
                                       klr_block_name(dst));
            }
        } else if (term->code == OP_IR_JMP_COND) {
            for (int i = 2; i <= 3; i++) {
                KlrBasicBlock *dst = insn_oper_value_as_bb(term, i);
                if (!num_edges(bb, dst)) {
                    errors += verify_error(fn, bb, "jumps to %s, which is not a successor",
                                           klr_block_name(dst));
                }
            }
        }
    }

    if (errors) return errors;

    KlrDomTree kdt;
    klr_domtree_build(&kdt, fn);

    basic_block_foreach(bb, fn) {
        if (!klr_reachable(&kdt, bb)) {
            errors += verify_error(fn, bb, "is unreachable");
            continue;
        }

        /* the phis, at the head of the block, one operand per in-edge */
        int at_head = 1;
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!klr_is_phi((KlrValue *)insn)) {
                at_head = 0;
                continue;
            }
            if (!at_head) {
                errors += verify_error(fn, bb, "phi %s follows another instruction",
                                       klr_value_name((KlrValue *)insn));
            }
            if (insn->filled != insn->num_opers) {
                errors +=
                    verify_error(fn, bb, "phi %s has %d operands of %d",
                                 klr_value_name((KlrValue *)insn), insn->filled, insn->num_opers);
            }
            if (insn->filled != bb->num_inedges) {
                errors +=
                    verify_error(fn, bb, "phi %s has %d operands, the block %d in-edges",
                                 klr_value_name((KlrValue *)insn), insn->filled, bb->num_inedges);
            }
            KlrEdge *edge;
            edge_in_foreach(edge, bb) {
                int operands = 0;
                for (int i = 0; i < insn->filled && i < insn->num_opers; i++) {
                    if (insn->phi_preds[i] == edge->src) operands++;
                }
                if (operands != num_edges(edge->src, bb)) {
                    errors +=
                        verify_error(fn, bb, "phi %s has %d operands for %s, which has %d edges",
                                     klr_value_name((KlrValue *)insn), operands,
                                     klr_block_name(edge->src), num_edges(edge->src, bb));
                }
            }
        }

        /* the operands: linked back, recorded, dominated by their definition */
        insn_foreach(insn, bb) {
            for (int i = 0; i < insn->num_opers; i++) {
                KlrOper *oper = &insn->opers[i];
                KlrValue *val = oper->use.ref;
                /* the reserved operand of a conditional jump is cleared */
                if (!val) {
                    if (insn->code != OP_IR_JMP_COND || i != 1) {
                        errors += verify_error(fn, bb, "%s: operand %d is cleared",
                                               klr_value_name((KlrValue *)insn), i);
                    }
                    continue;
                }
                if (oper->use.insn != insn || oper->use.oper != oper) {
                    errors += verify_error(fn, bb, "%s: operand %d is not linked back to it",
                                           klr_value_name((KlrValue *)insn), i);
                }
                if (!klr_is_insn(val)) continue;

                List *list = oper->use.is_def ? &val->def_list : &val->use_list;
                if (!in_list(list, &oper->use.use_link)) {
                    errors += verify_error(fn, bb, "%s: the %s of %s is not recorded",
                                           klr_value_name((KlrValue *)insn),
                                           oper->use.is_def ? "def" : "use", klr_value_name(val));
                }

                KlrInsn *def = (KlrInsn *)val;
                /* a phi reads on the edge of its predecessor */
                KlrBasicBlock *at = klr_is_phi((KlrValue *)insn) ? insn->phi_preds[i] : bb;
                if (!klr_reachable(&kdt, def->bb) || !klr_reachable(&kdt, at)) {
                    errors += verify_error(fn, bb, "%s reads %s, which is not reachable",
                                           klr_value_name((KlrValue *)insn), klr_value_name(val));
                    continue;
                }
                if (!klr_dominates(&kdt, def->bb, at)) {
                    errors += verify_error(fn, bb, "%s reads %s of %s, which does not dominate %s",
                                           klr_value_name((KlrValue *)insn), klr_value_name(val),
                                           klr_block_name(def->bb), klr_block_name(at));
                } else if (!klr_is_phi((KlrValue *)insn) && def->bb == bb &&
                           !precedes(def, insn, bb)) {
                    /*
                     * a phi reads at the end of its predecessor, where every definition of it
                     * precedes
                     */
                    errors += verify_error(fn, bb, "%s reads %s before its definition",
                                           klr_value_name((KlrValue *)insn), klr_value_name(val));
                }
            }
        }

        /* the use records: once per operand */
        insn_foreach(insn, bb) {
            int uses = 0;
            KlrUse *use;
            use_foreach(use, insn) {
                uses++;
                if (use->ref != (KlrValue *)insn || use->is_def || !use_points_back(use)) {
                    errors += verify_error(fn, bb, "%s: a use record does not point back to it",
                                           klr_value_name((KlrValue *)insn));
                }
            }
            if (uses != insn->use_count) {
                errors += verify_error(fn, bb, "%s: %d uses recorded, counted %d",
                                       klr_value_name((KlrValue *)insn), uses, insn->use_count);
            }

            int defs = 0;
            list_foreach(use, use_link, &insn->def_list) {
                defs++;
                if (use->ref != (KlrValue *)insn || !use->is_def || !use_points_back(use)) {
                    errors += verify_error(fn, bb, "%s: a def record does not point back to it",
                                           klr_value_name((KlrValue *)insn));
                }
            }
            if (defs != insn->def_count) {
                errors += verify_error(fn, bb, "%s: %d defs recorded, counted %d",
                                       klr_value_name((KlrValue *)insn), defs, insn->def_count);
            }
        }
    }

    klr_domtree_fini(&kdt);
    return errors;
}

/*
 * Check every function of the module after the pass `stage`, and abort on an
 * error, as ASSERT does.
 */
void kl_verify(KlrModule *m, const char *stage)
{
    if (!m || m->errors > 0) return;

    int errors = 0;
    KlrFunc *fn;
    func_foreach(fn, m) {
        errors += klr_verify_func(fn);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        func_foreach(fn, kls) {
            errors += klr_verify_func(fn);
        }
    }

    if (errors) {
        fprintf(stderr, "[verify] %d error(s) after %s\n", errors, stage);
        abort();
    }
}

#endif /* NDEBUG */

#ifdef __cplusplus
}
#endif
