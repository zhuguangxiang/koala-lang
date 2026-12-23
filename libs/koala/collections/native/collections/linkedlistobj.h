/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_LINKEDLIST_OBJECT_H_
#define _KOALA_LINKEDLIST_OBJECT_H_

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque element node: a GC object private to linkedlistobj.c (design §8.5). */
typedef struct _LinkedListNode LinkedListNode;

typedef struct _LinkedListObject {
    OBJECT_HEAD
    /* NULL-terminated doubly-linked chain of GC-allocated nodes: `first` and
     * `last` are NULL when empty. Nodes are never freed by hand -- unlinking
     * only rewires the links (through the pointer barrier) and shades the
     * dropped value, the sweep reclaims the node itself. */
    LinkedListNode *first;
    LinkedListNode *last;
    /* Cached length, so len()/empty()/index normalization are O(1). */
    size_t len;
    /* Structural modification counter. Iterators snapshot it and raise on
     * mismatch, turning "use after unlink" into a clean panic. */
    uint32_t mod_count;
} LinkedListObject;

extern TypeObject linkedlist_type;
#define IS_LINKEDLIST(ob) IS_TYPE((ob), &linkedlist_type)

extern TypeObject linkedlist_iter_type;
extern TypeObject linkedlist_rev_iter_type;

Object *kl_new_linkedlist(void);

/* Append `item` to the tail. O(1). */
void kl_linkedlist_append(Object *ob, TValue item);

int kl_linkedlist_len(Object *ob);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_LINKEDLIST_OBJECT_H_ */
