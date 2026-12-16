/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_GCNB_H_
#define _KOALA_GCNB_H_

#include <stdatomic.h>
#include <stdint.h>
#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * P-local new-black buffer (CMS v1, docs/koala_gc_cms_v1.md §3.4).
 * Private to the collector. Objects allocated black during GC_CO_MARK have
 * never gone through white->gray, so Remark must force-scan them to discover
 * their children; every such OBJECT/VALUES block is registered here by its
 * owner P. Unlike WBBuffer (fixed capacity, submitted to a locked queue when
 * full), this is a chunked singly-linked list grown locally with no lock and
 * no submission: the GC thread collects the whole list only at STW-2. Chunks
 * are plain malloc memory, never gc_alloc: registration runs inside the
 * allocation path and must not recurse into the collector.
 */

/* pointers per chunk, fixed (docs §3.4) */
#define GC_NB_CAP 256

typedef struct _NBChunk {
    struct _NBChunk *next;
    /* valid records; only the owner P writes while it owns the buffer */
    uint32_t count;
    void *entries[GC_NB_CAP];
} NBChunk;

/* The owner P's registration list. head is the first chunk, tail the current
 * append target; both NULL when empty. Only the owner P appends; the GC thread
 * takes the whole list at STW-2 (world stopped, no concurrent append). */
typedef struct _NewBlackBuffer {
    NBChunk *head;
    NBChunk *tail;
} NewBlackBuffer;

void gc_nb_init(NewBlackBuffer *nb);
/* free every chunk and reset to empty (owner teardown / fallback discard) */
void gc_nb_fini(NewBlackBuffer *nb);

/* malloc an empty buffer struct (init'd), NULL on failure; fini + free one.
 * The chunk list grows on demand during GC_CO_MARK, so only the tiny struct
 * is preallocated by gc_ready (mirrors gc_wb_alloc / gc_wb_free). */
NewBlackBuffer *gc_nb_new(void);
void gc_nb_delete(NewBlackBuffer *nb);

/* Owner P: register one new-black reference. The fast path is a lock-free
 * local store into the tail chunk; it performs one acquire load of force_full
 * and no other atomics. When the tail is full a new chunk is malloc'd and
 * appended. If force_full is already set the record is dropped (the cycle is
 * being abandoned, the full STW re-mark rediscovers it); if the chunk malloc
 * fails it sets force_full (monotonic within a cycle), keeps the
 * already-registered chunks and drops this record. It never waits for the GC
 * thread and never overwrites an existing record. */
void gc_nb_push(NewBlackBuffer *nb, void *ptr, _Atomic int *force_full);

/* STW only: detach the whole chunk list and reset the buffer to empty; the GC
 * thread now owns the returned list (NULL if empty). The owner cannot be
 * appending because the world is stopped. */
NBChunk *gc_nb_take(NewBlackBuffer *nb);
/* free a detached chunk list (after consuming, or to discard on fallback) */
void gc_nb_free_chunks(NBChunk *c);

/* total registered records across all chunks (inspection / tests) */
size_t gc_nb_count(const NewBlackBuffer *nb);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_GCNB_H_ */