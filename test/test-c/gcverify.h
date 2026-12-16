/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_TEST_GCVERIFY_H_
#define _KOALA_TEST_GCVERIFY_H_

#include <stddef.h>
#include "co/co.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Independent STW mark verification (CMS v1, docs/koala_gc_cms_v1.md §5.1).
 * Test API over the production VERIFY in src/runtime/gc.c (mandatory in
 * every CMS cycle since step 10B); gcverify.c re-exports it.
 * VERIFY re-walks the whole reachable graph from the roots with its OWN
 * visited set, work queue and parent chain — dedup never depends on object
 * colors, colors are only read for the checks and never written, and
 * gray_dq / remark_queue / new_black_queue are never touched. All
 * memory is plain malloc, never gc_alloc: VERIFY runs inside STW and must not
 * recurse into the collector. Resource exhaustion panics; VERIFY never falls
 * back to an unverified sweep.
 */

#ifndef GC_VERIFY_STATS_DEFINED
#define GC_VERIFY_STATS_DEFINED
typedef struct _GCVerifyStats {
    /* distinct blocks reached from the roots */
    size_t reachable;
    /* black but unreachable: floating garbage, allowed and kept */
    size_t floating;
} GCVerifyStats;
#endif

/* The VERIFY pass (docs §5.1). STW only: returns every P's spans, walks the
 * roots and the whole reachable graph read-only, then audits the entire heap
 * against the visited set. Panics on a reachable white block, any gray
 * residue, a dangling FREE reference or resource exhaustion; it never sweeps
 * and never changes a color or a CMS queue. `stats` may be NULL. Tests call it
 * directly on a hand-built graph (§5.1.6). */
void gc_verify(GCVerifyStats *stats);

/* non-zero while a VERIFY walk is in progress (the test-side gc_mark split) */
int gc_verify_active(void);

/* VERIFY-mode mirror of gc_mark_stack: the production gc_mark_stack calls
 * gc_mark internally (same translation unit), bypassing the test-side split,
 * so a G's _mark routes here while VERIFY is active. Reference extraction is
 * shared with production through gc_ref_obj. */
void gc_verify_scan_stack(KoalaState *ks);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_TEST_GCVERIFY_H_ */