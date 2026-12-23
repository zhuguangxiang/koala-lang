/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GCWB_H_
#define _KOALA_GCWB_H_

#include "list.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * P-local write-barrier record buffer (SATB deletion barrier, design §3.4).
 * Same level as MCache: only the owner P writes objs/n, so the fast path needs
 * no lock and no atomics. The buffer is malloc'd (non-GC memory): the barrier
 * may run inside the allocation path and must not recurse into the collector.
 * When full it is submitted to the global filled queue and replaced from the
 * free pool (or malloc); the GC thread consumes filled buffers and returns
 * them to the pool. link ties the buffer into whichever queue holds it.
 */
#define GC_WB_CAPACITY 256

typedef struct _WBCache {
    /* recorded old references, owner P only */
    void *objs[GC_WB_CAPACITY];
    /* number of records, owner P only */
    int n;
    /* filled-queue / free-pool linkage, guarded by the gcwb lock */
    List link;
} WBCache;

/* initialize / tear down the global filled queue, free pool and lock */
void gc_wb_init(void);
void gc_wb_fini(void);

/*
 * Record an old reference into the owner P's current buffer (*cur). When the
 * buffer is full it is flushed and replaced; on pool+malloc exhaustion
 * force_full is set and the existing records are preserved (§3.4/§9.1).
 */
void gc_wb_push(WBCache **cur, void *obj);

/*
 * Submit the current buffer (*cur) to the filled queue and replace it with an
 * empty one. A no-op when the buffer is empty or NULL. On exhaustion force_full
 * is set and *cur is left unchanged (records preserved).
 */
void gc_wb_flush(WBCache **cur);

/* GC thread: take a filled buffer to consume, NULL when none */
WBCache *gc_wb_take_filled(void);

/* GC thread: return a consumed buffer to the free pool (n reset) */
void gc_wb_return(WBCache *wb);

/*
 * force_full: monotonic within a collection cycle, set release / read acquire.
 * Any P sets it on buffer exhaustion; only the GC resets it at STW teardown
 * (step 4). Mutators never clear it.
 */
void gc_wb_force_full(void);
int gc_wb_force_full_get(void);
/* reset clears force_full and the buffer-fault cause together (step 5.0) */
void gc_wb_force_full_reset(void);

/*
 * buffer_fault (step 5.0): set alongside force_full when pool+malloc
 * exhaustion raised it, so STW-2 can classify the fallback cause (pressure
 * vs buffer). Same lifecycle: reset together with force_full at teardown.
 */
int gc_wb_buffer_fault_get(void);

/* fault injection: force pool+malloc allocation to fail (testing, §12 1.2) */
void gc_wb_set_fault(int on);

/* counters for tests / diagnostics */
int gc_wb_filled_count(void);
int gc_wb_free_count(void);

#ifdef __cplusplus
}
#endif

#endif