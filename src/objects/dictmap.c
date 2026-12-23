/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "dictmap.h"
#include "gc.h"
#include "log.h"
#include "safepoint.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DICTMAP_MIN_SIZE 8
#define DICTMAP_EMPTY    (-1)
#define DICTMAP_TOMB     (-2)

/*
 * gh-153: entries init/copy run in polled chunks so a stop-the-world handshake
 * never waits for a whole multi-MB block (the map-family pause_max regression).
 * 4096 entries is ~160 KB, far above GC_SMALL_MAX, so a block large enough to
 * poll mid-fill is always a zeroed large allocation: slots beyond the filled
 * prefix read as nil (TAG_NIL == 0) and the marker skips them. The unpublished
 * block is rooted with kl_gc_protect across the polls, and every copied ref is
 * still live in the old (published) block, so a mid-copy stop loses nothing.
 */
#define DICTMAP_POLL_CHUNK 4096

static void dictmap_copy_entries(DictMapEntry *dst, const DictMapEntry *src, int n)
{
    for (int i = 0; i < n; i += DICTMAP_POLL_CHUNK) {
        int chunk = n - i;
        if (chunk > DICTMAP_POLL_CHUNK) chunk = DICTMAP_POLL_CHUNK;
        memcpy(dst + i, src + i, (size_t)chunk * sizeof(DictMapEntry));
        kl_safepoint_poll();
    }
}

static void *dictmap_alloc(size_t n)
{
    void *p = malloc(n);
    if (!p) {
        log_fatal("dictmap alloc failed.");
        abort();
    }
    return p;
}

/*
 * The dense array lives in a scannable GC block (§8.5 C1): the GC may scan it
 * concurrently with mutator inserts/deletes/resizes, so it must never be
 * realloc'd or freed by hand. Whole-capacity scan (M3): every slot beyond the
 * live prefix holds no_value (nil tag), which the marker skips.
 */
typedef struct _DictEntries {
    OBJECT_HEAD;
    int capacity;
    DictMapEntry e[];
} DictEntries;

static void dict_entries_mark(Object *obj)
{
    DictEntries *b = (DictEntries *)obj;
    for (int i = 0; i < b->capacity; i++) {
        gc_mark_value(&b->e[i].key);
        gc_mark_value(&b->e[i].value);
    }
}

static TypeObject dict_entries_type = {
    ._type = &type_type,
    .name = "dict_entries",
    ._mark = dict_entries_mark,
};

static DictEntries *dictmap_entries_alloc(int cap)
{
    size_t bytes = sizeof(DictEntries) + (size_t)cap * sizeof(DictMapEntry);
    DictEntries *b = gc_alloc((int)bytes);
    /* gh-153: root the unpublished block across the polled init below */
    kl_gc_protect(&b);
    INIT_OBJECT_HEAD(b, &dict_entries_type, 0);
    b->capacity = cap;
    for (int i = 0; i < cap; i += DICTMAP_POLL_CHUNK) {
        int end = i + DICTMAP_POLL_CHUNK;
        if (end > cap) end = cap;
        for (int j = i; j < end; j++) {
            b->e[j].hash = DICTMAP_DEAD_HASH;
            b->e[j].key = no_value;
            b->e[j].value = no_value;
        }
        kl_safepoint_poll();
    }
    return b;
}

/* shade the old block (unless the owner is black) and publish the new one */
static void dictmap_publish_entries(DictMap *m, DictEntries *b)
{
    gc_wb_store_ptr(m->owner, &m->entries_blk, b);
    m->entries = b->e;
    m->capacity = b->capacity;
}

void dictmap_init(DictMap *m, Object *owner, DictMapEqualFunc equal)
{
    memset(m, 0, sizeof(*m));
    m->owner = owner;
    m->equal = equal;
}

void dictmap_fini(DictMap *m)
{
    free(m->indices);
    /* shade the live refs before dropping the storage; the block itself is
     * left to the sweep. Outside CO_MARK (e.g. dict_free during sweep) the
     * shade is a no-op. */
    if (m->entries_blk) {
        for (int i = 0; i < m->nentries; i++) {
            DictMapEntry *e = &m->entries[i];
            if (!dictmap_entry_live(e)) continue;
            gc_wb_shade(m->entries_blk, &e->key, 2);
        }
    }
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
    int old_nentries = m->nentries;
    for (int i = 0; i < old_nentries; i++) {
        /*
         * gh-153: poll so an STW handshake never waits for the whole rehash.
         * Mid-loop the entries hold a superset of the live refs (sources are
         * not cleared until the tail loop, overwrites are SATB-shaded), so a
         * stop here is mark-safe; indices stay old until published.
         */
        if (i % DICTMAP_POLL_CHUNK == 0) kl_safepoint_poll();
        DictMapEntry *e = &m->entries[i];
        if (!dictmap_entry_live(e)) continue;
        if (n != i) {
            /* shade the destination's old key/value before overwriting */
            gc_wb_shade(m->entries_blk, &m->entries[n].key, 2);
            m->entries[n] = *e;
        }
        size_t perturb = (size_t)e->hash;
        size_t j = perturb & mask;
        while (ni[j] != DICTMAP_EMPTY) {
            perturb >>= 5;
            j = (j * 5 + perturb + 1) & mask;
        }
        ni[j] = n;
        n++;
    }

    /* clear the vacated tail (whole-capacity scan keeps it visible): shade
     * the old key/value first, then tombstone the slot */
    for (int i = n; i < old_nentries; i++) {
        /* gh-153: live refs already sit in the prefix, so a stop here is safe */
        if (i % DICTMAP_POLL_CHUNK == 0) kl_safepoint_poll();
        DictMapEntry *e = &m->entries[i];
        gc_wb_shade(m->entries_blk, &e->key, 2);
        e->hash = DICTMAP_DEAD_HASH;
        e->key = no_value;
        e->value = no_value;
    }

    free(m->indices);
    m->indices = ni;
    m->size = newsize;
    m->mask = newsize - 1;
    m->grow_at = newsize * 2 / 3;
    m->nentries = n;
    m->version++;

    /* give back dense capacity when it is mostly unused: a fresh GC block,
     * the old one shaded and left to the sweep (no realloc, §8.5) */
    if (m->capacity > DICTMAP_MIN_SIZE && n * 2 < m->capacity) {
        int cap = DICTMAP_MIN_SIZE;
        while (cap < n * 2) cap <<= 1;
        DictEntries *b = NULL;
        /* gh-153: root the unpublished block across the polled copy */
        kl_gc_protect(&b);
        b = dictmap_entries_alloc(cap);
        dictmap_copy_entries(b->e, m->entries, n);
        dictmap_publish_entries(m, b);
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
        dictmap_publish_entries(m, dictmap_entries_alloc(DICTMAP_MIN_SIZE));
    }

    int slot;
    int ix = dictmap_lookup(m, hash, key, &slot);
    if (ix >= 0) {
        /* replace in place, insertion order preserved: shade the old value */
        DictMapEntry *e = &m->entries[ix];
        gc_wb_store(m->entries_blk, &e->value, *value);
        if (inserted) *inserted = 0;
        return &e->value;
    }

    if (m->nentries >= m->grow_at) {
        dictmap_resize(m);
        slot = dictmap_find_slot(m, hash);
    }
    if (m->nentries == m->capacity) {
        int cap = m->capacity << 1;
        DictEntries *b = NULL;
        /* gh-153: root the unpublished block across the polled copy */
        kl_gc_protect(&b);
        b = dictmap_entries_alloc(cap);
        dictmap_copy_entries(b->e, m->entries, m->nentries);
        dictmap_publish_entries(m, b);
    }

    DictMapEntry *e = &m->entries[m->nentries];
    e->hash = hash;
    /* fresh slot holds no_value: the shade is a no-op, the seqlock store
     * keeps a concurrent scanner safe (§8.1) */
    gc_wb_store(m->entries_blk, &e->key, *key);
    gc_wb_store(m->entries_blk, &e->value, *value);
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

    /* SATB: shade the old key/value before tombstoning (§10.2); the stores
     * themselves carry no old ref left to shade, so use the ordered store */
    gc_wb_shade(m->entries_blk, &e->key, 2);
    m->indices[slot] = DICTMAP_TOMB;
    e->hash = DICTMAP_DEAD_HASH;
    gc_wb_store_one(&e->key, no_value);
    gc_wb_store_one(&e->value, no_value);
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
