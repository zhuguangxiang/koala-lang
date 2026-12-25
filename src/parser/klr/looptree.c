/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "looptree.h"
#include "mm.h"

#ifdef __cplusplus
extern "C" {
#endif

int klr_is_loop_header(KlrDomTree *kdt, KlrBasicBlock *bb)
{
    if (!klr_reachable(kdt, bb)) return 0;
    KlrEdge *edge;
    edge_in_foreach(edge, bb) {
        if (klr_reachable(kdt, edge->src) && klr_dominates(kdt, bb, edge->src)) return 1;
    }
    return 0;
}

void klr_find_loop(KlrLoop *loop, KlrDomTree *kdt, KlrBasicBlock *header)
{
    loop->kdt = kdt;
    loop->header = header;
    loop->in_loop = mm_alloc(kdt->num_blocks);
    loop->preheader = NULL;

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

    /* the only pred of the header outside of the loop, NULL if there are several */
    edge_in_foreach(edge, header) {
        KlrBasicBlock *src = edge->src;
        if (!klr_reachable(kdt, src) || loop->in_loop[src->dom_index]) continue;
        if (loop->preheader) {
            loop->preheader = NULL;
            break;
        }
        loop->preheader = src;
    }
}

void klr_loop_fini(KlrLoop *loop) { mm_free(loop->in_loop); }

int klr_loop_contains(KlrLoop *loop, KlrBasicBlock *bb) { return loop->in_loop[bb->dom_index]; }

#ifdef __cplusplus
}
#endif
