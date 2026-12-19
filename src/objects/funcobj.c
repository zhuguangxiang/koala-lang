/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "atom.h"
#include "gc.h"
#include "jit/jit.h"
#include "modobj.h"

#ifdef __cplusplus
extern "C" {
#endif

static TValue _function_fmt(TValue *self, TValue *args, int nargs);

/*---------------------------------------------------------------------------+
 |  Koala Code type definition                                               |
 +---------------------------------------------------------------------------*/

/* textual form of a code function, appended to the formatter's buffer */
static void code_fmt(Buffer *buf, CodeObject *co)
{
    Object *owner = co->owner;
    if (!owner) {
        buf_write_fmt(buf, "<function(code) '%s'>", co->name);
    } else if (IS_MODULE(owner)) {
        ModuleObject *m = (ModuleObject *)owner;
        buf_write_fmt(buf, "<function(code) '%s' in module '%s'>", co->name, m->path);
    } else {
        TypeObject *tp = (TypeObject *)owner;
        buf_write_fmt(buf, "<method(code) '%s' of class '%s'>", co->name, tp->name);
    }
}

static TValue _code_str(TValue *self, TValue *args, int nargs)
{
    Object *obj = to_obj(self);
    ASSERT(IS_CODE(obj));
    CodeObject *co = (CodeObject *)obj;
    Object *owner = co->owner;

    Object *r;
    if (!owner) {
        r = kl_new_fmt_str("<function(code) '%s'>", co->name);
    } else if (IS_MODULE(owner)) {
        ModuleObject *m = (ModuleObject *)owner;
        r = kl_new_fmt_str("<function(code) '%s' in module '%s'>", co->name, m->path);
    } else {
        TypeObject *tp = (TypeObject *)owner;
        r = kl_new_fmt_str("<method(code) '%s' of class '%s'>", co->name, tp->name);
    }
    ASSERT(r);

    return obj_value(r);
}

static MethodDef code_methods[] = {
    { "to_str", _code_str },
    { "fmt", _function_fmt },
    { NULL },
};

static void code_free_hook(Object *obj)
{
    CodeObject *co = (CodeObject *)obj;
    kl_jit_free(co->jit);
    vector_fini(&co->local_names);
}

TypeObject code_type = {
    ._type = &type_type,
    .name = "code",
    .flags = TP_FLAGS_CLASS,
    .methdefs = code_methods,
    ._free = code_free_hook,
};

Object *kl_new_code(char *name, Object *owner)
{
    CodeObject *code = gc_alloc_perm_obj(code, 0);
    INIT_OBJECT_HEAD(code, &code_type, 0);
    code->name = atom(name);
    code->owner = owner;
    vector_init(&code->local_names, sizeof(LocalName));
    return (Object *)code;
}

/*---------------------------------------------------------------------------+
 |  C-Func type definition                                                   |
 +---------------------------------------------------------------------------*/

/* textual form of a native function, appended to the formatter's buffer */
static void cfunc_fmt(Buffer *buf, CFuncObject *fo)
{
    Object *owner = fo->owner;
    if (!owner) {
        buf_write_fmt(buf, "<function(native) '%s'>", fo->name);
    } else if (IS_MODULE(owner)) {
        ModuleObject *m = (ModuleObject *)owner;
        buf_write_fmt(buf, "<function(native) '%s' in module '%s'>", fo->name, m->path);
    } else {
        TypeObject *tp = (TypeObject *)owner;
        buf_write_fmt(buf, "<method(native) '%s' of class '%s'>", fo->name, tp->name);
    }
}

static TValue _cfunc_str(TValue *self, TValue *args, int nargs)
{
    Object *obj = to_obj(self);
    ASSERT(IS_CFUNC(obj));
    CFuncObject *fo = (CFuncObject *)obj;
    Object *owner = fo->owner;

    Object *r;
    if (!owner) {
        r = kl_new_fmt_str("<function(native) '%s'>", fo->name);
    } else if (IS_MODULE(owner)) {
        ModuleObject *m = (ModuleObject *)owner;
        r = kl_new_fmt_str("<function(native) '%s' in module '%s'>", fo->name, m->path);
    } else {
        TypeObject *tp = (TypeObject *)owner;
        r = kl_new_fmt_str("<method(native) '%s' of class '%s'>", fo->name, tp->name);
    }
    ASSERT(r);

    return obj_value(r);
}

static MethodDef cfunc_methods[] = {
    { "to_str", _cfunc_str },
    { "fmt", _function_fmt },
    { NULL },
};

static void cfunc_free_hook(Object *obj)
{
    CFuncObject *fo = (CFuncObject *)obj;
    if (fo->not_impl) free(fo->priv);
}

TypeObject cfunc_type = {
    ._type = &type_type,
    .name = "cfunc",
    .flags = TP_FLAGS_CLASS,
    .methdefs = cfunc_methods,
    ._free = cfunc_free_hook,
};

Object *kl_new_cfunc(char *name, NativeFunc fn, Object *owner)
{
    CFuncObject *cfunc = gc_alloc_perm_obj(cfunc, 0);
    INIT_OBJECT_HEAD(cfunc, &cfunc_type, 0);
    cfunc->name = atom(name);
    cfunc->func = fn;
    cfunc->owner = owner;
    return (Object *)cfunc;
}

static TValue _function_fmt(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    Formatter *fmt = kl_arg_obj_as(0, fmt_type);
    Object *obj = to_obj(self);

    /* written into the formatter's buffer: no str object is made */
    if (IS_CODE(obj)) {
        code_fmt(&fmt->buf, (CodeObject *)obj);
    } else {
        ASSERT(IS_CFUNC(obj));
        cfunc_fmt(&fmt->buf, (CFuncObject *)obj);
    }
    return no_value;
}

#ifdef __cplusplus
}
#endif
