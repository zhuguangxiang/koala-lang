/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "dictmap.h"
#include "log.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DICTMAP_MIN_SIZE 8
#define DICTMAP_EMPTY    (-1)
#define DICTMAP_TOMB     (-2)

static void *dictmap_alloc(size_t n)
{
    void *p = malloc(n);
    if (!p) {
        log_fatal("dictmap alloc failed.");
        abort();
    }
    return p;
}

static void *dictmap_realloc(void *p, size_t n)
{
    void *q = realloc(p, n);
    if (!q) {
        log_fatal("dictmap realloc failed.");
        abort();
    }
    return q;
}

void dictmap_init(DictMap *m, DictMapEqualFunc equal)
{
    memset(m, 0, sizeof(*m));
    m->equal = equal;
}

void dictmap_fini(DictMap *m)
{
    free(m->indices);
    free(m->entries);
    memset(m, 0, sizeof(*m));
}

/* Smallest power-of-two table size that fits `count` live entries. */
static int dictmap_size_for(int count)
{
    int size = DICTMAP_MIN_SIZE;
    while (size <= count * 3) size <<= 1;
    return size;
}

/* CPython-style probing: i = (5*i + perturb + 1) & mask, perturb >>= 5.
 * Find `key` in the index table (m->size > 0). On hit return the dense
 * index and set *slot to its table slot. On miss return -1 and set *slot
 * to a reusable slot (earliest tombstone preferred) for insertion. */
static int dictmap_lookup(DictMap *m, uint64_t hash, TValue *key, int *slot)
{
    size_t perturb;
    size_t i;
    int freeslot;
    int version;

restart:
    version = m->version;
    perturb = (size_t)hash;
    i = perturb & (size_t)m->mask;
    freeslot = -1;

    for (;;) {
        int32_t ix = m->indices[i];
        if (ix == DICTMAP_EMPTY) {
            if (freeslot >= 0) i = (size_t)freeslot;
            *slot = (int)i;
            return -1;
        }
        if (ix == DICTMAP_TOMB) {
            if (freeslot < 0) freeslot = (int)i;
        } else {
            DictMapEntry *e = &m->entries[ix];
            if (e->hash == hash) {
                /* copy the key: equal may run user code */
                TValue ek = e->key;
                int eq = m->equal(&ek, key);
                /* equal may have mutated the map (insert / delete / resize):
                 * every position found so far is stale, start over */
                if (m->version != version) goto restart;
                if (eq) {
                    *slot = (int)i;
                    return ix;
                }
            }
        }
        perturb >>= 5;
        i = (i * 5 + perturb + 1) & (size_t)m->mask;
    }
}

/* Find an insertable slot without calling equal (key known absent). */
static int dictmap_find_slot(DictMap *m, uint64_t hash)
{
    size_t perturb = (size_t)hash;
    size_t i = perturb & (size_t)m->mask;
    int freeslot = -1;

    for (;;) {
        int32_t ix = m->indices[i];
        if (ix == DICTMAP_EMPTY) {
            if (freeslot >= 0) return freeslot;
            return (int)i;
        }
        if (ix == DICTMAP_TOMB && freeslot < 0) freeslot = (int)i;
        perturb >>= 5;
        i = (i * 5 + perturb + 1) & (size_t)m->mask;
    }
}

/* Rebuild the index table sized from the live count and compact the dense
 * array (dropping tombstones, preserving insertion order). Keys are unique
 * so no equal callback runs here: no user code, no GC, no reentrancy. */
static void dictmap_resize(DictMap *m)
{
    int newsize = dictmap_size_for(m->count);

    int32_t *ni = dictmap_alloc((size_t)newsize * sizeof(int32_t));
    for (int i = 0; i < newsize; i++) ni[i] = DICTMAP_EMPTY;

    size_t mask = (size_t)(newsize - 1);
    int n = 0;
    for (int i = 0; i < m->nentries; i++) {
        DictMapEntry *e = &m->entries[i];
        if (!dictmap_entry_live(e)) continue;
        if (n != i) m->entries[n] = *e;
        size_t perturb = (size_t)e->hash;
        size_t j = perturb & mask;
        while (ni[j] != DICTMAP_EMPTY) {
            perturb >>= 5;
            j = (j * 5 + perturb + 1) & mask;
        }
        ni[j] = n;
        n++;
    }

    free(m->indices);
    m->indices = ni;
    m->size = newsize;
    m->mask = newsize - 1;
    m->grow_at = newsize * 2 / 3;
    m->nentries = n;
    m->version++;

    /* give back dense capacity when it is mostly unused */
    if (m->capacity > DICTMAP_MIN_SIZE && n * 2 < m->capacity) {
        int cap = DICTMAP_MIN_SIZE;
        while (cap < n * 2) cap <<= 1;
        m->entries = dictmap_realloc(m->entries, (size_t)cap * sizeof(DictMapEntry));
        m->capacity = cap;
    }
}

TValue *dictmap_get(DictMap *m, uint64_t hash, TValue *key)
{
    if (m->size == 0) return NULL;
    int slot;
    int ix = dictmap_lookup(m, hash, key, &slot);
    if (ix < 0) return NULL;
    return &m->entries[ix].value;
}

TValue *dictmap_set(DictMap *m, uint64_t hash, TValue *key, TValue *value, int *inserted)
{
    /* lazy first allocation: empty dicts/sets cost nothing */
    if (m->size == 0) {
        m->indices = dictmap_alloc(DICTMAP_MIN_SIZE * sizeof(int32_t));
        for (int i = 0; i < DICTMAP_MIN_SIZE; i++) m->indices[i] = DICTMAP_EMPTY;
        m->size = DICTMAP_MIN_SIZE;
        m->mask = DICTMAP_MIN_SIZE - 1;
        m->grow_at = DICTMAP_MIN_SIZE * 2 / 3;
        m->entries = dictmap_alloc(DICTMAP_MIN_SIZE * sizeof(DictMapEntry));
        m->capacity = DICTMAP_MIN_SIZE;
    }

    int slot;
    int ix = dictmap_lookup(m, hash, key, &slot);
    if (ix >= 0) {
        /* replace in place, insertion order preserved */
        DictMapEntry *e = &m->entries[ix];
        e->value = *value;
        if (inserted) *inserted = 0;
        return &e->value;
    }

    if (m->nentries >= m->grow_at) {
        dictmap_resize(m);
        slot = dictmap_find_slot(m, hash);
    }
    if (m->nentries == m->capacity) {
        int cap = m->capacity << 1;
        m->entries = dictmap_realloc(m->entries, (size_t)cap * sizeof(DictMapEntry));
        m->capacity = cap;
    }

    DictMapEntry *e = &m->entries[m->nentries];
    e->hash = hash;
    e->key = *key;
    e->value = *value;
    m->indices[slot] = m->nentries;
    m->nentries++;
    m->count++;
    m->version++;
    if (inserted) *inserted = 1;
    return &e->value;
}

int dictmap_del(DictMap *m, uint64_t hash, TValue *key, TValue *key_out, TValue *val_out)
{
    if (m->size == 0) return 0;
    int slot;
    int ix = dictmap_lookup(m, hash, key, &slot);
    if (ix < 0) return 0;

    DictMapEntry *e = &m->entries[ix];
    if (key_out) *key_out = e->key;
    if (val_out) *val_out = e->value;

    m->indices[slot] = DICTMAP_TOMB;
    e->hash = DICTMAP_DEAD_HASH;
    e->key = no_value;
    e->value = no_value;
    m->count--;
    m->version++;

    /* Shrink only when a strictly smaller table fits. Without this guard,
     * counts in [size/6, size/4) pass count*4 < size but rebuild to the
     * SAME size: every delete would pay a full O(n) rebuild (O(n^2) for a
     * mass-delete loop). Resize also compacts away tombstones. */
    if (m->count * 4 < m->size && dictmap_size_for(m->count) < m->size) {
        dictmap_resize(m);
    }
    return 1;
}

/* Scan for the next live dense slot from `pos` towards `dir` (+1/-1). */
static int dictmap_scan(DictMap *m, int pos, int dir)
{
    while (pos >= 0 && pos < m->nentries) {
        if (dictmap_entry_live(&m->entries[pos])) return pos;
        pos += dir;
    }
    return -1;
}

void dictmap_iter_init(DictMap *m, DictMapIter *it, int reverse, int step)
{
    ASSERT(step > 0);
    it->map = m;
    it->reverse = reverse;
    it->step = step;
    it->cur = -1;
    if (reverse) {
        it->next = dictmap_scan(m, m->nentries - 1, -1);
    } else {
        it->next = dictmap_scan(m, 0, 1);
    }
}

int dictmap_iter_next(DictMapIter *it)
{
    DictMap *m = it->map;
    /* the dense array may have shrunk under the cached position: stop
     * instead of reading out of bounds (mutation during iteration is
     * unsupported, but it must not crash) */
    if (it->next < 0 || it->next >= m->nentries) {
        it->cur = -1;
        it->next = -1;
        return 0;
    }

    int dir = 1;
    if (it->reverse) dir = -1;

    /* the cached slot may have been deleted since the last call */
    it->next = dictmap_scan(m, it->next, dir);
    if (it->next < 0) {
        it->cur = -1;
        return 0;
    }
    it->cur = it->next;

    int pos = it->cur;
    for (int i = 0; i < it->step; i++) {
        pos = dictmap_scan(m, pos + dir, dir);
        if (pos < 0) break;
    }
    it->next = pos;
    return 1;
}

#ifdef __cplusplus
}
#endif