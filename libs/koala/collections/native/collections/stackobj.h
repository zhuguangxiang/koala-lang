/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_STACK_OBJECT_H_
#define _KOALA_STACK_OBJECT_H_

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _StackObject {
    OBJECT_HEAD
    /* Elements are `TValue` in a scannable GC VALUES block (design §8.5): the
     * collector may scan it concurrently with push/pop, so it is never
     * realloc'd or freed by hand -- growth publishes a new block and leaves the
     * old one to the sweep. The top of the stack is slot `size - 1`.
     *
     * The whole block is scanned, not just [0, size): a popped slot keeps its
     * old value until a later push overwrites it (through the barrier), so the
     * reference stays covered without an extra shade on pop. */
    TValue *array;
    /* allocated slots, zero before the first push */
    int capacity;
    /* live slots, the top is size - 1 */
    int size;
} StackObject;

extern TypeObject stack_type;
#define IS_STACK(ob) IS_TYPE((ob), &stack_type)

Object *kl_new_stack(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_STACK_OBJECT_H_ */
