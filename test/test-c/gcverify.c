/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Test entry to the production VERIFY (CMS v1 step 10B, docs §5.1). VERIFY
 * now lives in src/runtime/gc.c and is mandatory for every CMS cycle; the
 * MARK/VERIFY split sits in the production gc_mark, so every _mark,
 * gc_mark_value and gc_mark_stack already routes to the read-only walk.
 * This shim white-box includes gc.c and only re-exports the test API so the
 * hand-built-graph tests (§5.1.6) keep calling gc_verify directly.
 */

#include "../../src/runtime/gc.c"

#include "gcverify.h"

#ifdef __cplusplus
extern "C" {
#endif

int gc_verify_active(void) { return gc_verify_mode; }

/* the production gc_mark_stack marks through the split: no mirror needed */
void gc_verify_scan_stack(KoalaState *ks) { gc_mark_stack(ks); }

void gc_verify(GCVerifyStats *stats) { gc_verify_run(stats); }

#ifdef __cplusplus
}
#endif
