/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "hashset.h"
#include "abstract.h"
#include "gc.h"
#include "listobj.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Iterator over hashset elements, in insertion order. */
typedef struct _HashSetIterObject {
    OBJECT_HEAD;
    HashSetObject *set;
    int64_t step;
    DictMapIter iter;
} HashSetIterObject;

static int _hashset_key_eq_(TValue *key_a, TValue *key_b)
{
    // fast-path

    if (is_int(key_a) && is_int(key_b)) {
        // int64/32/16/8 doesn't have cmp function
        return key_a->ival == key_b->ival;
    }

    if (is_float(key_a) && is_float(key_b)) {
        // float64/32/16/8 doesn't have cmp function
        return key_a->fval == key_b->fval;
    }

    if (is_uint(key_a) && is_uint(key_b)) {
        // uint64/32/16/8 doesn't have cmp function
        return (uint64_t)key_a->ival == (uint64_t)key_b->ival;
    }

    if (is_bool(key_a) && is_bool(key_b)) {
        // bool doesn't have cmp function
        return key_a->ival == key_b->ival;
    }

    TValue ret = kl_call_eq(key_a, key_b);
    // TODO: how to handle error in hashmap
    if (is_error(&ret)) return 0;

    return to_bool(&ret);
}

/*
 * Set primitives on top of DictMap. A set has no values, so the value slot
 * always holds no_value: the whole-capacity scan of the dense block skips
 * the nil tag and only the keys are traced. All SATB barriers live inside
 * dictmap (§10.2), so switching the storage wires them up for free.
 */

/* Insert `key` if absent; 1 when added, 0 when an equal element was already
 * present. An existing element is kept as is (dictmap_set replaces only the
 * value slot, which carries nothing here). */
static int _hashset_put(HashSetObject *set, TValue *key, uint64_t hash)
{
    TValue v = no_value;
    int inserted = 0;
    dictmap_set(&set->map, hash, key, &v, &inserted);
    return inserted;
}

static int _hashset_has(HashSetObject *set, TValue *key, uint64_t hash)
{
    return dictmap_get(&set->map, hash, key) != NULL;
}

static int _hashset_del(HashSetObject *set, TValue *key, uint64_t hash)
{
    return dictmap_del(&set->map, hash, key, NULL, NULL);
}

/*
 * Copy every element of `src` into `out`, reusing the stored hashes (keys
 * are unique, so re-hashing would only cost time). Each key is copied out
 * and protected before dictmap_set may run user code: an equal callback
 * can resize `src` and swap its entries block (§10.2 callback boundary).
 */
static void _hashset_copy_all(HashSetObject *out, HashSetObject *src)
{
    DictMapIter it;
    dictmap_iter_init(&src->map, &it, 0, 1);
    while (dictmap_iter_next(&it)) {
        DictMapEntry *e = dictmap_iter_entry(&it);
        TValue k = e->key;
        uint64_t h = e->hash;
        kl_gc_protect_value(k);
        _hashset_put(out, &k, h);
    }
}

/* Forward declaration — _hashset_init reuses update logic for the
 * optional Iterable parameter. */
static TValue _hashset_update(TValue *self, TValue *args, int nargs);

static TValue _hashset_init(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    dictmap_init(&set->map, (Object *)set, _hashset_key_eq_);
    if (is_nil(&args[0])) return no_value;
    return _hashset_update(self, args, nargs);
}

static TValue _hashset_len(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 0);
    return int64_value(dictmap_count(&set->map));
}

static TValue _hashset_empty(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 0);
    return bool_value(dictmap_count(&set->map) == 0);
}

static TValue _hashset_contains(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *key = &args[0];

    unsigned int hash;
    TValue hr = kl_call_hash(key, &hash);
    if (is_error(&hr)) return error_value;
    return bool_value(_hashset_has(set, key, hash));
}

/* Insert `key` if absent and return true; leave the set untouched and
 * return false if an equal key is already present. Unlike _dict_insert,
 * there is no value to overwrite, so the existing-element branch is a
 * pure no-op. */
static TValue _hashset_add(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *key = &args[0];

    unsigned int hash;
    TValue hr = kl_call_hash(key, &hash);
    if (is_error(&hr)) return error_value;
    return bool_value(_hashset_put(set, key, hash));
}

/* Remove `v` from the set. Return true if the element was present and
 * was removed, false if it was absent — no panic, unlike dict.remove
 * which must return V and therefore panics on a missing key. Aligns
 * with Java Set.remove / Rust HashSet::remove semantics (bool return,
 * silent on miss); Python's set.remove raises KeyError and set.discard
 * returns None, so neither maps onto this signature directly. */
static TValue _hashset_remove(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *key = &args[0];

    unsigned int hash;
    TValue hr = kl_call_hash(key, &hash);
    if (is_error(&hr)) return error_value;
    return bool_value(_hashset_del(set, key, hash));
}

static TValue _hashset_clear(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 0);
    /* Release the index table and shade the live keys; the dense block is
     * left to the sweep. Reinitialize so the set is usable again, empty. */
    dictmap_fini(&set->map);
    dictmap_init(&set->map, (Object *)set, _hashset_key_eq_);
    return no_value;
}

/* Snapshot all elements into a fresh list, in insertion order. Mirrors the
 * _dict_keys / _dict_values build-a-list-from-map pattern, but returns the
 * list directly instead of wrapping it in an iterator. */
static TValue _hashset_to_list(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 0);
    Object *list = kl_new_list();
    kl_gc_protect(&list);
    DictMapIter it;
    dictmap_iter_init(&set->map, &it, 0, 1);
    while (dictmap_iter_next(&it)) {
        DictMapEntry *entry = dictmap_iter_entry(&it);
        /* copy out before append may run user code / GC (§10.2) */
        TValue k = entry->key;
        kl_gc_protect_value(k);
        kl_list_append(list, k);
    }
    return obj_value(list);
}

/* pub func update(items Iterable[T])
 *
 * Add all elements from `items` to the set in place. */
static TValue _hashset_update(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    if (IS_HASHSET(src_obj)) {
        _hashset_copy_all(set, (HashSetObject *)src_obj);
        return no_value;
    }

    if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_put(set, &item, h);
        }
        return no_value;
    }

    if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_put(set, &item, h);
        }
        return no_value;
    }

    UNREACHABLE();
}

/* pub func __bitor__(other Iterable[T]) hashset[T]
 *
 * Return a new set with elements from self and other (self | other).
 * The receiver is left untouched. */
static TValue _hashset_bitor(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    /* Clone self into a fresh hashset. */
    Object *res = kl_new_hashset();
    HashSetObject *out = (HashSetObject *)res;
    kl_gc_protect(&res);
    _hashset_copy_all(out, set);

    /* Merge other into the clone. */
    if (IS_HASHSET(src_obj)) {
        _hashset_copy_all(out, (HashSetObject *)src_obj);
    } else if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_put(out, &item, h);
        }
    } else if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_put(out, &item, h);
        }
    } else {
        UNREACHABLE();
    }

    return obj_value(res);
}

/* pub func __bitand__(other Iterable[T]) hashset[T]
 *
 * Return a new set with elements common to self and other (self & other).
 * Iterates `other` and keeps only elements present in self — O(m) with
 * O(1) lookups, no temporary materialization needed. */
static TValue _hashset_bitand(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    Object *res = kl_new_hashset();
    HashSetObject *out = (HashSetObject *)res;
    kl_gc_protect(&res);

    if (IS_HASHSET(src_obj)) {
        HashSetObject *src_set = (HashSetObject *)src_obj;
        DictMapIter it;
        dictmap_iter_init(&src_set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            if (_hashset_has(set, &k, h)) _hashset_put(out, &k, h);
        }
    } else if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (_hashset_has(set, &item, h)) _hashset_put(out, &item, h);
        }
    } else if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (_hashset_has(set, &item, h)) _hashset_put(out, &item, h);
        }
    } else {
        UNREACHABLE();
    }

    return obj_value(res);
}

/* pub func __sub__(other Iterable[T]) hashset[T]
 *
 * Return a new set with elements in self that are not in other
 * (self - other). Clones self then removes every element of other. */
static TValue _hashset_sub(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    /* Clone self. */
    Object *res = kl_new_hashset();
    HashSetObject *out = (HashSetObject *)res;
    kl_gc_protect(&res);
    _hashset_copy_all(out, set);

    /* Remove every element of other from the clone. */
    if (IS_HASHSET(src_obj)) {
        HashSetObject *src_set = (HashSetObject *)src_obj;
        DictMapIter it;
        dictmap_iter_init(&src_set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            _hashset_del(out, &k, h);
        }
    } else if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_del(out, &item, h);
        }
    } else if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            _hashset_del(out, &item, h);
        }
    } else {
        UNREACHABLE();
    }

    return obj_value(res);
}

/* pub func is_subset(other Iterable[T]) bool
 *
 * Return true if every element in self is in other.
 * Fast-path: other is hashset → O(n) with O(1) lookups, no allocation.
 * General: materialize other into a temp hashset, then check. */
static TValue _hashset_is_subset(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    /* Fast-path: other is a hashset. */
    if (IS_HASHSET(src_obj)) {
        HashSetObject *src_set = (HashSetObject *)src_obj;
        DictMapIter it;
        dictmap_iter_init(&set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            if (!_hashset_has(src_set, &k, h)) return bool_value(0);
        }
        return bool_value(1);
    }

    /* General path: materialize other into a GC-rooted temp hashset so the
     * accumulated keys stay live across the per-element hash/eq GC points
     * (a stack-local map would not be scanned by the collector). */
    Object *temp_obj = kl_new_hashset();
    kl_gc_protect(&temp_obj);
    HashSetObject *temp = (HashSetObject *)temp_obj;

    if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) goto cleanup_err;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) goto cleanup_err;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) goto cleanup_err;
            _hashset_put(temp, &item, h);
        }
    } else if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) goto cleanup_err;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) goto cleanup_err;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) goto cleanup_err;
            _hashset_put(temp, &item, h);
        }
    } else {
        UNREACHABLE();
    }

    /* Check self ⊆ temp. */
    {
        int result = 1;
        DictMapIter it;
        dictmap_iter_init(&set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            if (!_hashset_has(temp, &k, h)) {
                result = 0;
                break;
            }
        }
        return bool_value(result);
    }

cleanup_err:
    return error_value;
}

/* pub func is_superset(other Iterable[T]) bool
 *
 * Return true if every element in other is in self.
 * Iterates other and checks membership in self (always O(1) dictmap_get).
 * Short-circuits on the first miss. */
static TValue _hashset_is_superset(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    if (IS_HASHSET(src_obj)) {
        HashSetObject *src_set = (HashSetObject *)src_obj;
        DictMapIter it;
        dictmap_iter_init(&src_set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            if (!_hashset_has(set, &k, h)) return bool_value(0);
        }
        return bool_value(1);
    }

    if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (!_hashset_has(set, &item, h)) return bool_value(0);
        }
        return bool_value(1);
    }

    if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (!_hashset_has(set, &item, h)) return bool_value(0);
        }
        return bool_value(1);
    }

    UNREACHABLE();
}

/* pub func sym_diff(other Iterable[T]) hashset[T]
 *
 * Return a new set with elements in self or other, but not both.
 * Algorithm: clone self, then for each elem in other:
 *   - if elem in self → remove from result (in both → exclude)
 *   - if elem not in self → add to result (only in other → include)
 * Duplicates in other are harmless: remove is idempotent on a missing
 * key, add checks before inserting. O(n+m). */
static TValue _hashset_sym_diff(TValue *self, TValue *args, int nargs)
{
    HashSetObject *set = SELF_AS(hashset_type);
    ASSERT(nargs == 1);
    TValue *src = &args[0];
    Object *src_obj = to_obj(src);

    /* Clone self into result. */
    Object *res = kl_new_hashset();
    HashSetObject *out = (HashSetObject *)res;
    kl_gc_protect(&res);
    _hashset_copy_all(out, set);

    if (IS_HASHSET(src_obj)) {
        HashSetObject *src_set = (HashSetObject *)src_obj;
        DictMapIter it;
        dictmap_iter_init(&src_set->map, &it, 0, 1);
        while (dictmap_iter_next(&it)) {
            DictMapEntry *e = dictmap_iter_entry(&it);
            TValue k = e->key;
            uint64_t h = e->hash;
            kl_gc_protect_value(k);
            if (_hashset_has(set, &k, h)) {
                _hashset_del(out, &k, h);
            } else {
                _hashset_put(out, &k, h);
            }
        }
    } else if (kl_is_seq(src_obj)) {
        TValue len_tv = kl_call_len(src);
        if (is_error(&len_tv)) return error_value;
        size_t n = (size_t)to_int64(&len_tv);
        for (size_t i = 0; i < n; ++i) {
            TValue idx = int64_value((int64_t)i);
            TValue item = kl_call_get_item(src, &idx);
            if (is_error(&item)) return error_value;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (_hashset_has(set, &item, h)) {
                _hashset_del(out, &item, h);
            } else {
                _hashset_put(out, &item, h);
            }
        }
    } else if (kl_is_iter(src_obj)) {
        TValue it = kl_call_iter(src, 1);
        if (is_error(&it)) return error_value;
        kl_gc_protect_value(it);
        while (1) {
            TValue item = kl_call_next(&it);
            if (is_error(&item)) return error_value;
            if (is_nil(&item)) break;
            kl_gc_protect_value(item);
            unsigned int h;
            TValue hr = kl_call_hash(&item, &h);
            if (is_error(&hr)) return error_value;
            if (_hashset_has(set, &item, h)) {
                _hashset_del(out, &item, h);
            } else {
                _hashset_put(out, &item, h);
            }
        }
    } else {
        UNREACHABLE();
    }

    return obj_value(res);
}

static MethodDef hashset_methods[] = {
    { "__init__", _hashset_init },
    { "len", _hashset_len },
    { "empty", _hashset_empty },
    { "__contains__", _hashset_contains },
    { "add", _hashset_add },
    { "remove", _hashset_remove },
    { "clear", _hashset_clear },
    { "to_list", _hashset_to_list },
    { "update", _hashset_update },
    { "is_subset", _hashset_is_subset },
    { "is_superset", _hashset_is_superset },
    { "__bitor__", _hashset_bitor },
    { "__bitand__", _hashset_bitand },
    { "__sub__", _hashset_sub },
    { "sym_diff", _hashset_sym_diff },
    { NULL },
};

/* the dense entries block is the only GC-visible storage of the set */
static void hashset_mark(Object *obj)
{
    HashSetObject *set = (HashSetObject *)obj;
    gc_mark(set->map.entries_blk);
}

static void hashset_free(Object *obj)
{
    HashSetObject *set = (HashSetObject *)obj;
    dictmap_fini(&set->map);
}

/* pub class hashset[T] : MutableSet[T] { ... } */
TypeObject hashset_type = {
    ._type = &type_type,
    .name = "hashset",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(HashSetObject),
    ._mark = hashset_mark,
    ._free = hashset_free,
    .methdefs = hashset_methods,
};

/* __init__(s hashset[T], step int): panics on step <= 0. Mirrors
 * _init_dict_iter with reverse hard-wired to 0 — hashset has no
 * reversed() counterpart. */
static TValue _hashset_iter_init(TValue *self, TValue *args, int nargs)
{
    HashSetIterObject *iter = SELF_AS(hashset_iter_type);
    ASSERT(nargs == 2);
    HashSetObject *set = kl_arg_obj_as(0, hashset_type);
    int64_t step = kl_arg_int64(1);
    if (step <= 0) {
        raise_exc("step must be positive");
        return error_value;
    }
    iter->set = set;
    iter->step = step;
    dictmap_iter_init(&set->map, &iter->iter, 0, step);
    return no_value;
}

static TValue _hashset_iter_has_next(TValue *self, TValue *args, int nargs)
{
    HashSetIterObject *iter = SELF_AS(hashset_iter_type);
    ASSERT(nargs == 0);
    return bool_value(dictmap_iter_has_next(&iter->iter));
}

/* next() T? — returns nil at exhaustion, matching dict_keys_iter_next. */
static TValue _hashset_iter_next(TValue *self, TValue *args, int nargs)
{
    HashSetIterObject *iter = SELF_AS(hashset_iter_type);
    ASSERT(nargs == 0);
    if (!dictmap_iter_next(&iter->iter)) return nil_value;
    DictMapEntry *entry = dictmap_iter_entry(&iter->iter);
    return entry->key;
}

/* next_strict() T — panics at exhaustion. */
static TValue _hashset_iter_next_strict(TValue *self, TValue *args, int nargs)
{
    TValue ret = _hashset_iter_next(self, args, nargs);
    if (is_nil(&ret)) {
        raise_exc("No more elements in HashSetIter");
        return error_value;
    }
    return ret;
}

static MethodDef hashset_iter_methods[] = {
    { "__init__", _hashset_iter_init },
    { "has_next", _hashset_iter_has_next },
    { "next", _hashset_iter_next },
    { "next_strict", _hashset_iter_next_strict },
    { NULL },
};

/* the iterator holds raw entry pointers, so the set must outlive it */
static void hashset_iter_mark(Object *obj)
{
    HashSetIterObject *iter = (HashSetIterObject *)obj;
    gc_mark(iter->set);
}

/* class HashSetIter[T] : Iterator[T] { ... } */
TypeObject hashset_iter_type = {
    ._type = &type_type,
    .name = "HashSetIter",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(HashSetIterObject),
    ._mark = hashset_iter_mark,
    .methdefs = hashset_iter_methods,
};

Object *kl_new_hashset(void)
{
    HashSetObject *set = gc_alloc_obj(set);
    INIT_OBJECT_HEAD(set, &hashset_type, 0);
    dictmap_init(&set->map, (Object *)set, _hashset_key_eq_);
    return (Object *)set;
}

#ifdef __cplusplus
}
#endif
