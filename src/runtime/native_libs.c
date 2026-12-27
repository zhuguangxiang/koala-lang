/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "abstract.h"
#include "modobj.h"
#include "str.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Cycle/depth guard of the default fmt (issue-gh-144). The stack holds the
 * objects being expanded on this thread; fmt may run on any M thread, so the
 * state is thread-local. Past the limit, or on an object already on the
 * stack, the value collapses to `Name{...}` instead of recursing forever.
 */
#define FMT_MAX_DEPTH 16
static __thread Object *fmt_stack[FMT_MAX_DEPTH];
static __thread int fmt_depth;

/* `module.Name`, the module prefix omitted for std/builtin (as _type_fmt does) */
static void _fmt_type_name(Buffer *buf, TypeObject *tp)
{
    const char *path = kl_mo_path(tp->module);
    if (strcmp(path, "std/builtin") != 0) {
        buf_write_str(buf, path);
        buf_write_char(buf, '.');
    }
    buf_write_str(buf, tp->name);
}

/*
 * Default fmt of a class instance (issue-gh-144): expand the Koala-visible
 * fields in declaration order as `module.Name{field: value, ...}`. Each value
 * goes through kl_call_fmt, so a field with its own fmt uses it. Types without
 * Koala-visible fields (native/opaque types, empty classes) keep the old
 * identity form `<module.Name object at %p>`.
 */
static TValue _default_fmt(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);
    Formatter *fmt = kl_arg_obj_as(0, fmt_type);

    TypeObject *tp = kl_typeof(self);
    ASSERT(tp);

    /* written into the formatter's buffer: no str object is made */
    if (!(tp->flags & TP_FLAGS_CLASS) || vector_empty(&tp->fields)) {
        ModuleObject *m = (ModuleObject *)tp->module;
        buf_write_fmt(&fmt->buf, "<%s.%s object at %p>", m->path, tp->name, (void *)self->obj);
        return no_value;
    }

    Object *obj = to_obj(self);

    /* already being expanded (a reference cycle), or nested too deep */
    int seen = 0;
    for (int i = 0; i < fmt_depth; i++) {
        if (fmt_stack[i] == obj) {
            seen = 1;
            break;
        }
    }

    if (seen || fmt_depth >= FMT_MAX_DEPTH) {
        _fmt_type_name(&fmt->buf, tp);
        buf_write_str(&fmt->buf, "{...}");
        return no_value;
    }

    fmt_stack[fmt_depth++] = obj;

    _fmt_type_name(&fmt->buf, tp);
    buf_write_char(&fmt->buf, '{');

    InstObject *inst = (InstObject *)obj;
    int first = 1;

    Object *ob;
    vector_foreach(ob, &tp->fields) {
        if (!ob) continue;

        FieldObject *field = (FieldObject *)ob;
        if (field->index < 0 || (size_t)field->index >= inst->_nfields) continue;

        if (!first) buf_write_str(&fmt->buf, ", ");
        first = 0;

        buf_write_str(&fmt->buf, field->name);
        buf_write_str(&fmt->buf, ": ");

        TValue *fv = &inst->fields[field->index];

        /* quote str fields so empty or whitespace text stays visible */
        int quoted = (kl_typeof(fv) == &str_type);
        if (quoted) buf_write_char(&fmt->buf, '"');
        kl_call_fmt(fv, fmt);
        if (quoted) buf_write_char(&fmt->buf, '"');
    }

    buf_write_char(&fmt->buf, '}');

    fmt_depth--;

    return no_value;
}

static TValue _default_hash(TValue *self, TValue *args, int nargs)
{
    /* The same object may be a plain value `{TAG_OBJECT, obj}` or a trait value `{itab, obj}`. */
    unsigned int hash = mem_hash(&self->obj, sizeof(void *));
    return int64_value(hash);
}

/* A heap object, held directly or as a trait value. */
static int _is_object(TValue *v)
{
    if (is_ref(v)) return 1;
    if (!is_intf(v)) return 0;

    IntfTable *itab = v->itab;
    return tp_is_ref_type(itab->tp);
}

/* The same object may be a plain value `{TAG_OBJECT, obj}` or a trait value `{itab, obj}`. */
static int _same_object(TValue *a, TValue *b)
{
    return _is_object(a) && _is_object(b) && a->obj == b->obj;
}

static TValue _default___eq__(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);

    /*
     * two nils are equal; _same_object only compares heap objects, and nil
     * is not an object, so it must be handled before falling through
     */
    if (is_nil(self) && is_nil(args)) return bool_value(1);

    return bool_value(_same_object(self, args));
}

static TValue _default___ne__(TValue *self, TValue *args, int nargs)
{
    ASSERT(nargs == 1);

    /* two nils are equal, hence not unequal; see _default___eq__ */
    if (is_nil(self) && is_nil(args)) return bool_value(0);

    return bool_value(!_same_object(self, args));
}

Object *kl_get_native(Object *m, char *name)
{
    ModuleObject *mo = (ModuleObject *)m;
    NativeLib *lib;
    vector_foreach(lib, &mo->libs) {
        Object *ob = stbl_find_obj(&lib->symbols, name);
        if (ob) return ob;
    }

    if (match_suffix(name, "fmt")) {
        Object *ob = kl_new_cfunc("fmt", _default_fmt, NULL);
        return ob;
    } else if (match_suffix(name, "hash")) {
        Object *ob = kl_new_cfunc("hash", _default_hash, NULL);
        return ob;
    } else if (match_suffix(name, "__eq__")) {
        Object *ob = kl_new_cfunc("__eq__", _default___eq__, NULL);
        return ob;
    } else if (match_suffix(name, "__ne__")) {
        Object *ob = kl_new_cfunc("__ne__", _default___ne__, NULL);
        return ob;
    }

    return NULL;
}

int kl_reg_func(NativeLib *lib, char *name, NativeFunc fn)
{
    Object *obj = kl_new_cfunc(name, fn, NULL);
    stbl_add_obj(&lib->symbols, name, obj);
    return 0;
}

int kl_reg_meth(NativeLib *lib, char *cls, char *meth, NativeFunc fn)
{
    char full_name[256];
    snprintf(full_name, sizeof(full_name), "%s$%s", cls, meth);
    Object *obj = kl_new_cfunc(full_name, fn, NULL);
    stbl_add_obj(&lib->symbols, full_name, obj);
    return 0;
}

int kl_reg_type(NativeLib *lib, TypeObject *tp)
{
    kl_init_type(tp);

    MethodDef *def = tp->methdefs;
    while (def && def->name) {
        if (def->cfunc) {
            kl_reg_meth(lib, tp->name, def->name, def->cfunc);
        }
        ++def;
    }

    stbl_add_obj(&lib->symbols, tp->name, (Object *)tp);

    return 0;
}

#ifdef __cplusplus
}
#endif
