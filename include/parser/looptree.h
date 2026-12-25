/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_LOOPTREE_H_
#define _KOALA_LOOPTREE_H_

#include "domtree.h"
#include "ir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Natural loops of a function, discovered from its dominator tree. A loop is
 * the natural loop of a header H: the latches are the preds of H dominated by
 * H, the body is H plus the blocks reaching a latch without passing H. Shared
 * by the SSA loop passes (LICM, unroll).
 *
 * The domtree is a snapshot: a loop built from it is stale once the CFG
 * changes, rebuild the domtree and the loop after adding or removing blocks or
 * edges.
 */
typedef struct _KlrLoop {
    KlrDomTree *kdt;
    KlrBasicBlock *header;
    /* dom index -> in the loop */
    char *in_loop;
    /*
     * the only pred of the header outside of the loop, NULL if there are none
     * or several
     */
    KlrBasicBlock *preheader;
} KlrLoop;

/* A reachable block which is the destination of a back edge. */
int klr_is_loop_header(KlrDomTree *kdt, KlrBasicBlock *bb);

/*
 * The natural loop of `header`, which must be a loop header. Fills the body
 * bitmap and the preheader.
 */
void klr_find_loop(KlrLoop *loop, KlrDomTree *kdt, KlrBasicBlock *header);

void klr_loop_fini(KlrLoop *loop);

int klr_loop_contains(KlrLoop *loop, KlrBasicBlock *bb);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_LOOPTREE_H_ */
