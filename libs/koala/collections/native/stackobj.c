/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "collections/stackobj.h"
#include "abstract.h"
#include "gc.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Smallest block worth allocating, mirroring LIST_MINIMUM_CAPACITY. */
#define STACK_MINIMUM_CAPACITY 4

/* Stacks longer than STACK_FMT_MAX only show STACK_FMT_EDGE items at each end. */
#define STACK_FMT_MAX  10
#define STACK_FMT_EDGE 4

/*
 * Make room for `extra` more elements. The storage is a GC VALUES block, so it
 * is never grown in place: allocate a new block, copy the live prefix, then
 * publish it through the pointer barrier (shades the old block unless the stack
 * is already black). The old block is left to the sweep, never freed here.
 */
static void stack_expand(StackObject *stack, int extra)
{
    if (stack->size + extra <= stack->capacity) return;

    int need = stack->size + extra;
    int capacity = stack->capacity;
    if (capacity < STACK_MINIMUM_CAPACITY) capacity = STACK_MINIMUM_CAPACITY;
    while (capacity < need) capacity *= 2;

    /* the stack is only a C local across the allocation */
    kl_gc_protect(&stack);

    TValue *array = gc_alloc_values(capacity);
    if (stack->size > 0) memcpy(array, stack->array, sizeof(TValue) * stack->size);
    gc_wb_store_ptr(stack, (void **)&stack->array, array);
    stack->capacity = capacity;
}

// __init__()
static TValue _stack_init(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);
    stack->array = NULL;
    stack->capacity = 0;
    stack->size = 0;
    return no_value;
}

// len() -> int
static TValue _stack_len(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);
    return int64_value(stack->size);
}

// empty() -> bool
static TValue _stack_empty(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);
    return bool_value(stack->size == 0);
}

// push(v T)
static TValue _stack_push(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    StackObject *stack = SELF_AS(stack_type);

    kl_gc_protect_value(args[0]);

    stack_expand(stack, 1);
    /* the slot may still hold a popped value (C2): overwrite through the barrier */
    gc_wb_values_store(stack->array, &stack->array[stack->size], args[0]);
    stack->size++;
    return no_value;
}

// pop() -> T
static TValue _stack_pop(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);

    if (stack->size == 0) {
        raise_exc_str("pop from empty stack");
        return error_value;
    }

    /* No shade: the value stays physically in the block, which the GC scans
     * whole, so it remains covered until a later push overwrites the slot. */
    return stack->array[--stack->size];
}

// peek() -> T
static TValue _stack_peek(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);

    if (stack->size == 0) {
        raise_exc_str("peek from empty stack");
        return error_value;
    }

    return stack->array[stack->size - 1];
}

// clear()
static TValue _stack_clear(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    StackObject *stack = SELF_AS(stack_type);

    /* Drop the block: the pointer barrier shades it, bringing every element
     * into the snapshot, and the sweep reclaims it. */
    gc_wb_store_ptr(stack, (void **)&stack->array, NULL);
    stack->capacity = 0;
    stack->size = 0;
    return no_value;
}

// fmt(f Formatter)
static TValue _stack_fmt(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    StackObject *stack = SELF_AS(stack_type);
    Formatter *fmt = kl_arg_fmt(0);

    int size = stack->size;

    buf_write_str(&fmt->buf, "Stack([");

    if (size <= STACK_FMT_MAX) {
        for (int i = 0; i < size; ++i) {
            if (i > 0) buf_write_str(&fmt->buf, ", ");
            /* copy before the callback: user code may grow the stack and swap
             * the block under us */
            TValue item = stack->array[i];
            kl_call_fmt(&item, fmt);
        }
    } else {
        /* Show the first STACK_FMT_EDGE and the last STACK_FMT_EDGE items. */
        for (int i = 0; i < STACK_FMT_EDGE; ++i) {
            if (i > 0) buf_write_str(&fmt->buf, ", ");
            TValue item = stack->array[i];
            kl_call_fmt(&item, fmt);
        }

        buf_write_str(&fmt->buf, ", ..., ");

        for (int i = size - STACK_FMT_EDGE; i < size; ++i) {
            if (i > size - STACK_FMT_EDGE) buf_write_str(&fmt->buf, ", ");
            TValue item = stack->array[i];
            kl_call_fmt(&item, fmt);
        }
    }

    buf_write_str(&fmt->buf, "])");
    return no_value;
}

static MethodDef stack_methods[] = {
    { "__init__", _stack_init }, { "len", _stack_len }, { "empty", _stack_empty },
    { "push", _stack_push },     { "pop", _stack_pop }, { "peek", _stack_peek },
    { "clear", _stack_clear },   { "fmt", _stack_fmt }, { NULL },
};

/*
 * The elements live in a GC VALUES block, which the collector scans itself
 * (whole capacity, empty slots are nil): marking the block is enough. No _free
 * hook -- there is no non-GC resource left, the sweep reclaims the block.
 */
static void stack_mark(Object *obj)
{
    StackObject *stack = (StackObject *)obj;
    gc_mark(stack->array);
}

/* pub class Stack[T] { ... } */
TypeObject stack_type = {
    ._type = &type_type,
    .name = "Stack",
    .flags = TP_FLAGS_CLASS,
    .objsize = sizeof(StackObject),
    ._mark = stack_mark,
    .methdefs = stack_methods,
};

Object *kl_new_stack(void)
{
    StackObject *stack = gc_alloc_obj(stack);
    INIT_OBJECT_HEAD(stack, &stack_type, 0);
    stack->array = NULL;
    stack->capacity = 0;
    stack->size = 0;
    return (Object *)stack;
}

#ifdef __cplusplus
}
#endif
