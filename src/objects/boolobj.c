/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/*---------------------------------------------------------------------------+
 |  Boolean type definition                                                  |
 +---------------------------------------------------------------------------*/

static TValue _bool_fmt(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    int v = to_raw_bool(self);
    Formatter *fobj = kl_arg_obj_as(0, fmt_type);
    buf_write_str(&fobj->buf, v ? "true" : "false");
    return no_value;
}

static TValue _bool_to_str(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 0);
    int v = to_raw_bool(self);
    char *text = v ? "true" : "false";
    Object *sobj = kl_new_nstr(text, strlen(text));
    return obj_value(sobj);
}

/*
 * A bool comparison operand: a direct bool value or a bool carried in an
 * interface table. Heterogeneous dict / hashset keys reach __eq__/__ne__
 * at runtime even though the front-end rejects `bool == non-bool` in typed
 * code; a non-bool operand is simply not equal, never an abort (issue-18).
 */
static int _bool_operand(TValue *v)
{
    if (is_bool(v)) return 1;
    if (!is_intf(v)) return 0;

    IntfTable *itab = (IntfTable *)v->itab;
    if (!itab) return 0;

    return itab->tp == &bool_type;
}

static TValue _bool_eq(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    if (!_bool_operand(&args[0])) return bool_value(0);
    return bool_value(to_raw_bool(self) == to_raw_bool(&args[0]));
}

static TValue _bool_ne(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    if (!_bool_operand(&args[0])) return bool_value(1);
    return bool_value(to_raw_bool(self) != to_raw_bool(&args[0]));
}

static MethodDef bool_methods[] = {
    { "fmt", _bool_fmt },
    { "to_str", _bool_to_str },
    { "__eq__", _bool_eq },
    { "__ne__", _bool_ne },
    { NULL },
};

TypeObject bool_type = {
    ._type = &type_type,
    .name = "bool",
    .flags = TP_FLAGS_VALUE,
    .tag = TAG_BOOL,
    .methdefs = bool_methods,
};

#ifdef __cplusplus
}
#endif
