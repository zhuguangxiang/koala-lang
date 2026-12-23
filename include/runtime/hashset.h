/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_HASHSET_OBJECT_H_
#define _KOALA_HASHSET_OBJECT_H_

#include "dictmap.h"
#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * A set is a DictMap whose value slot is unused (always no_value): the keys
 * are the elements. Sharing dict's open-addressing map gives the set the
 * same scannable dense storage and the same SATB barriers (§10.2, step 6.2).
 * Iteration keeps following insertion order, which the previous chained
 * HashMap already provided through its ord_list.
 */
typedef struct _HashSetObject {
    OBJECT_HEAD
    DictMap map;
} HashSetObject;

extern TypeObject hashset_type;
#define IS_HASHSET(ob) IS_TYPE((ob), &hashset_type)

Object *kl_new_hashset(void);

extern TypeObject hashset_iter_type;

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_HASHSET_OBJECT_H_ */
