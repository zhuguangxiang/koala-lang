/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_DICTMAP_H_
#define _KOALA_DICTMAP_H_

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Open-addressing map backing dict and hashset (a set is a map whose value
 * slot is unused). Other users stay on the generic chained HashMap in
 * common/. Python-style compact layout:
 *
 *   indices: sparse open-addressing table of int32 dense indices,
 *            -1 = empty slot, -2 = tombstone;
 *   entries: dense append-only array of {hash, key, value} in insertion
 *            order, so iteration is a sequential scan (cache friendly)
 *            and no per-entry malloc/free is needed.
 *
 * A deleted dense slot is marked with DICTMAP_DEAD_HASH (valid hashes are
 * 32-bit, so UINT64_MAX can never collide). Resize rebuilds the index table
 * and compacts the dense array; keys are unique, so no equal callback (and
 * thus no user code / GC) runs during a resize.
 *
 * Iterators hold dense indices, not entry pointers, so they survive an
 * entries realloc. A resize compacts tombstones and may shift positions:
 * mutating the map during iteration is unsupported (as before), but the
 * iterator stops safely instead of reading out of bounds if the dense
 * array shrank under it.
 */

typedef int (*DictMapEqualFunc)(TValue *a, TValue *b);

/* hash sentinel marking a deleted dense slot */
#define DICTMAP_DEAD_HASH UINT64_MAX

typedef struct _DictMapEntry {
    uint64_t hash;
    TValue key;
    TValue value;
} DictMapEntry;

typedef struct _DictMap {
    /* logical GC host (the dict object): gc_wb_store_ptr checks its color
     * when swapping the entries storage block (§8.5 C3) */
    Object *owner;
    /* open-addressing index table, power-of-two sized (0 before 1st insert).
     * Pure int32, no references: malloc'd, never read by the GC. */
    int32_t *indices;
    int size;
    int mask;
    /* resize when nentries reaches this (2/3 of size) */
    int grow_at;
    /* head of the scannable GC block holding the dense array (§8.5 C1);
     * swapped via gc_wb_store_ptr, old block shaded and left to sweep */
    void *entries_blk;
    /* dense entry array in insertion order (points inside entries_blk) */
    DictMapEntry *entries;
    /* dense slots in use (live + tombstones) */
    int nentries;
    /* allocated dense slots */
    int capacity;
    /* live entries */
    int count;
    /* bumped on every structural change (insert / delete / resize): lets
     * lookup detect an equal callback that mutated the map and restart */
    int version;
    /* hash equality function */
    DictMapEqualFunc equal;
} DictMap;

void dictmap_init(DictMap *m, Object *owner, DictMapEqualFunc equal);

/* Release the index table; shade the live entries and leave the entries GC
 * block to the sweep (never freed here, §8.5). The map is zeroed after. */
void dictmap_fini(DictMap *m);

static inline int dictmap_count(DictMap *m) { return m->count; }

static inline int dictmap_entry_live(DictMapEntry *e) { return e->hash != DICTMAP_DEAD_HASH; }

/* Return a pointer to the value slot for `key`, or NULL if absent. */
TValue *dictmap_get(DictMap *m, uint64_t hash, TValue *key);

/* Insert (key, value) or replace the value of an existing key in place
 * (insertion order preserved). Returns the value slot; *inserted (optional)
 * is 1 for a fresh key, 0 for a replacement. */
TValue *dictmap_set(DictMap *m, uint64_t hash, TValue *key, TValue *value, int *inserted);

/* Remove `key`; return 1 and copy out key/value (optional) if it was
 * present, 0 if absent. */
int dictmap_del(DictMap *m, uint64_t hash, TValue *key, TValue *key_out, TValue *val_out);

/* Insertion-order iterator over live entries, mirroring HashMapIter. */
typedef struct _DictMapIter {
    DictMap *map;
    int reverse;
    int step;
    /* dense index of the entry returned by the last next(), -1 before it */
    int cur;
    /* dense index of the next live entry, -1 when exhausted */
    int next;
} DictMapIter;

void dictmap_iter_init(DictMap *m, DictMapIter *it, int reverse, int step);

static inline int dictmap_iter_has_next(DictMapIter *it)
{
    if (it->next < 0) return 0;
    /* keep in sync with iter_next: a shrink may have invalidated the
     * cached position */
    if (it->next >= it->map->nentries) return 0;
    return 1;
}

/* Advance to the next live entry; 1 continue, 0 finished. */
int dictmap_iter_next(DictMapIter *it);

static inline DictMapEntry *dictmap_iter_entry(DictMapIter *it)
{
    return &it->map->entries[it->cur];
}

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_DICTMAP_H_ */
