/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "args.h"
#include "atom.h"
#include "buffer.h"
#include "klc.h"
#include "log.h"
#include "modobj.h"
#include "not_impl.h"
#include "str.h"

#ifdef __cplusplus
extern "C" {
#endif

Object *kl_load_module(char *path);

/* set when a 'link' library fails to load; the launcher must exit non-zero on it. */
static int _load_failed;

int kl_has_load_error(void) { return _load_failed; }

/* set when a module's top-level code (__init__) raises an uncaught error;
 * the launcher turns it into exit status KL_EXIT_INIT_ERROR (issue-60).
 */
static int _init_failed;

int kl_has_init_error(void) { return _init_failed; }

static TValue *get_global_var(Object *m, char *name)
{
    ModuleObject *mo = (ModuleObject *)m;
    Object *ob = kl_mo_find(m, name);
    if (!ob) return NULL;
    ASSERT(IS_GLOBAL(ob));
    GlobalObject *gobj = (GlobalObject *)ob;
    int index = gobj->index;
    ASSERT(index >= 0 && index < mo->num_values);
    TValue *val = mo->values + index;
    return val;
}

// Parse a @mock target string and register the stub into the global mock registry.
// Target forms: "<pkg>.<func>" (e.g. "os.getenv" or "std/os.getenv") or
// "<pkg>.<Class>.<method>" (e.g. "calc.Calc.compute"). The registry key turns each
// '.' separator into "::", so the lookup side can rebuild it from the import entry.
static void _register_mock_target(char *target, Object *stub)
{
    if (!strchr(target, '.')) {
        log_warn("invalid @mock target '%s', expected 'pkg.func' or 'pkg.Class.method'", target);
        return;
    }

    char key[512];
    size_t k = 0;
    for (char *p = target; *p && k + 2 < sizeof(key); p++) {
        if (*p == '.') {
            key[k++] = ':';
            key[k++] = ':';
        } else {
            key[k++] = *p;
        }
    }
    key[k] = '\0';

    kl_mock_register(key, stub);
    log_info("registered mock: %s -> stub '%s'", target, ((CodeObject *)stub)->name);
}

// Look up a mock stub for a symbol defined in the module being loaded. Patching
// the definition side (local slots, module symbol table, type method table) is
// the single source of truth: same-module calls read the local slots, and
// cross-module imports resolve through kl_mo_find / kl_type_find, which read the
// very tables patched here. Tries the full package path first, then the short
// name (last '/' segment).
static Object *_lookup_local_mock(char *pkg, char *kls, char *name)
{
    char key[512];
    if (kls)
        snprintf(key, sizeof(key), "%s::%s::%s", pkg, kls, name);
    else
        snprintf(key, sizeof(key), "%s::%s", pkg, name);
    Object *stub = kl_mock_lookup(key);
    if (stub) return stub;

    char *slash = strrchr(pkg, '/');
    if (!slash) return NULL;
    if (kls)
        snprintf(key, sizeof(key), "%s::%s::%s", slash + 1, kls, name);
    else
        snprintf(key, sizeof(key), "%s::%s", slash + 1, name);
    return kl_mock_lookup(key);
}

static void resolve_import(Object *_m)
{
    ModuleObject *m = (ModuleObject *)_m;

    ImportEntry *e;
    vector_foreach_ptr(e, &m->import_table) {
        Object *obj = NULL;

        Object *mod = kl_load_module(e->path);
        if (!mod) {
            panic("failed to resolve import: module '%s' is not found", e->path);
            return;
        }

        if (e->kind == IMPORT_KIND_FUNC || e->kind == IMPORT_KIND_GLOBAL ||
            e->kind == IMPORT_KIND_TYPE) {
            obj = kl_mo_find(mod, e->name);
            if (!obj) {
                panic("failed to resolve import: symbol '%s::%s' is not found", e->path, e->name);
                return;
            }
        } else {
            ASSERT(e->kind == IMPORT_KIND_METHOD);

            Object *cls = kl_mo_find(mod, e->kls);
            if (!cls || !IS_TYPE(cls, &type_type)) {
                panic("failed to resolve import: class '%s::%s' is not found", e->path, e->kls);
                return;
            }

            obj = kl_type_find((TypeObject *)cls, e->name);
            if (!obj) {
                panic("failed to resolve import: symbol '%s::%s' is not found", e->kls, e->name);
                return;
            }
        }

        e->address = obj;
        if (e->kind == IMPORT_KIND_TYPE) {
            ASSERT(vector_size(&m->types) == e->slot_index);
            vector_push_back(&m->types, &obj);
        } else if (e->kind == IMPORT_KIND_GLOBAL) {
            ASSERT(vector_size(&m->globals) == e->slot_index);
            vector_push_back(&m->globals, &obj);
        } else if (e->kind == IMPORT_KIND_FUNC || e->kind == IMPORT_KIND_METHOD) {
            ASSERT(vector_size(&m->funcs) == e->slot_index);
            vector_push_back(&m->funcs, &obj);
        }
    }
}

static void __load_const(Object *m, KlcConst *item)
{
    switch (item->type) {
        case KLC_CONST_NONE: {
            kl_mo_add_none(m);
            break;
        }

        case KLC_CONST_INT: {
            if (item->sign)
                kl_mo_add_int(m, (int64_t)item->ival, item->type_info);
            else
                kl_mo_add_uint(m, item->ival, item->type_info);
            break;
        }

        case KLC_CONST_BF16:
        case KLC_CONST_FLT: {
            kl_mo_add_float(m, item->fval, item->type_info);
            break;
        }

        case KLC_CONST_BOOL: {
            kl_mo_add_bool(m, (int)item->ival);
            break;
        }

        case KLC_CONST_SHORT_ASCII:
        case KLC_CONST_SHORT_UTF8:
        case KLC_CONST_ASCII:
        case KLC_CONST_UTF8: {
            kl_mo_add_str(m, item->sval, item->len);
            break;
        }

        case KLC_CONST_BYTES: {
            kl_mo_add_bytes(m, item->sval, item->len);
            break;
        }

        case KLC_CONST_SHORT_TUPLE:
        case KLC_CONST_TUPLE: {
            Vector *vec = item->val;
            kl_mo_add_tuple(m, vec);
            break;
        }

        case KLC_CONST_RANGE: {
            Vector *vec = item->val;
            kl_mo_add_range(m, vec);
            break;
        }

        case KLC_CONST_SLICE: {
            Vector *vec = item->val;
            kl_mo_add_slice(m, vec);
            break;
        }

        case KLC_CONST_SHORT_LIST:
        case KLC_CONST_LIST: {
            UNREACHABLE();
            Vector *vec = item->val;
            kl_mo_add_list(m, vec);
            break;
        }

        case KLC_CONST_DICT: {
            UNREACHABLE();
            Vector *vec = item->val;
            kl_mo_add_dict(m, vec);
            break;
        }

        default: {
            NYI();
            break;
        }
    }
}

static const char *native_suffix(void)
{
#if defined(__APPLE__)
    return ".dylib";
#elif defined(_WIN32)
    return ".dll";
#else
    return ".so";
#endif
}

/* Locate 'libname' for a 'link' entry without relying on LD_LIBRARY_PATH:
 * first next to the .klc that links it (build and install layouts keep the
 * .so beside the .klc), then along KOALA_PATH under the package's namespace
 * directory and at the root itself. Returns a malloc'd path, or NULL to
 * fall back to the dynamic loader's own search.
 */
static char *_find_native_lib(const char *libname, const char *klc_path, char *pkg_name)
{
    char buf[PATH_MAX];

    if (klc_path) {
        const char *slash = strrchr(klc_path, '/');
        if (slash) {
            snprintf(buf, sizeof(buf), "%.*s/%s", (int)(slash - klc_path), klc_path, libname);
            if (!access(buf, R_OK)) return strdup(buf);
        }
    }

    char *koala_path = getenv("KOALA_PATH");
    if (!koala_path) return NULL;

    // namespace directory = first segment of the package path ("koala/tls" -> "koala/")
    char ns[256];
    const char *slash = strchr(pkg_name, '/');
    if (slash)
        snprintf(ns, sizeof(ns), "%.*s/", (int)(slash - pkg_name), pkg_name);
    else
        ns[0] = '\0';

    char *paths = strdup(koala_path);
    if (!paths) return NULL;
    char *found = NULL;
    for (char *tok = strtok(paths, ":"); tok; tok = strtok(NULL, ":")) {
        if (!*tok) continue;
        if (ns[0]) {
            snprintf(buf, sizeof(buf), "%s/%s%s", tok, ns, libname);
            if (!access(buf, R_OK)) {
                found = strdup(buf);
                break;
            }
        }
        snprintf(buf, sizeof(buf), "%s/%s", tok, libname);
        if (!access(buf, R_OK)) {
            found = strdup(buf);
            break;
        }
    }
    free(paths);
    return found;
}

/* 'link "xx"' must load and export <pkg>_native_lib_init; natives that are
 * merely unimplemented get 'not_impl' (DESIGN §7.1). */
static void _load_native(ModuleObject *mo, char *name, char *pkg_name, char *klc_path)
{
    char libname[256];
    snprintf(libname, sizeof(libname), "lib%s%s", name, native_suffix());

    char *filename = NULL;
    char *found = NULL;

    if (strcmp(name, "koala")) {
        found = _find_native_lib(libname, klc_path, pkg_name);
        filename = found ? found : libname;
    }

    void *handle = dlopen(filename, RTLD_LAZY | RTLD_LOCAL);
    free(found);

    if (!handle) {
        char *err = dlerror();
        if (!err) err = "unknown error";
        fprintf(stderr, "error: failed to load native library '%s': %s\n", libname, err);
        _load_failed = 1;
        return;
    }

    char buf[256];
    char *slash = strrchr(pkg_name, '/');
    snprintf(buf, sizeof(buf), "%s_native_lib_init", slash ? slash + 1 : pkg_name);

    typedef void (*InitFunc)(NativeLib *);
    InitFunc init_func = dlsym(handle, buf);

    if (!init_func) {
        char *err = dlerror();
        if (!err) err = "unknown error";
        const char *libdesc = libname;
        if (!filename) libdesc = "the main program";
        fprintf(stderr, "error: native library '%s' has no init function '%s': %s\n", libdesc, buf,
                err);
        _load_failed = 1;
        dlclose(handle);
        return;
    }

    NativeLib *lib = malloc(sizeof(*lib));
    lib->name = name;
    lib->handle = handle;
    stbl_init(&lib->symbols);
    init_func(lib);
    vector_push_back(&mo->libs, &lib);
}

static TypeObject *find_tp_from_native(Object *m, char *name)
{
    Object *obj = kl_get_native(m, name);
    if (obj) {
        ASSERT(IS_TYPE(obj, &type_type));
        TypeObject *tp = (TypeObject *)obj;
        return tp;
    }
    return NULL;
}

static Object *_find_module(char *path)
{
    Object *m = kl_find_module(path);
    if (m) {
        ModuleObject *mo = (ModuleObject *)m;
        if (!(mo->flags & MOD_FLAGS_READY)) {
            fprintf(stderr, "warning: circular dependency detected: %s\n", path);
        }
    }
    return m;
}

static Object *_load_module(char *path)
{
    KlcFile *klc = read_klc_file(path, 1);
    if (!klc) return NULL;

    char *pkg_name = klc->pkg_path;
    int test_mode = kl_get_cmd_opt()->test_mode;
    Object *m = kl_new_module(pkg_name);
    ModuleObject *mo = (ModuleObject *)m;

    uint8_t *codes = NULL;
    uint32_t size = klc_get_bytecodes(klc, &codes);
    kl_mo_set_code(m, (uint32_t *)codes, size / 4);

    int num_rt_consts = klc->num_rt_consts;
    Vector *rt_consts = klc->objs + ITEM_RT_CONST;
    KlcConst *kc;
    vector_foreach(kc, rt_consts) {
        if (!kc) continue;
        if (num_rt_consts <= 0) break;
        __load_const(m, kc);
        --num_rt_consts;
    }

    // process imports

    Vector *imports = klc->objs + ITEM_IMPORT;
    KlcImport *imp;
    vector_foreach(imp, imports) {
        if (!imp) continue;
        KlcConst *ns = klc_get_rt_const(klc, imp->ns_index);
        KlcConst *kls = klc_get_rt_const(klc, imp->kls_index);
        KlcConst *sym = klc_get_rt_const(klc, imp->sym_index);
        char *kls_name = kls ? kls->sval : NULL;
        kl_mo_add_import(m, imp->kind, ns->sval, kls_name, sym->sval, imp->slot_index);
    }

    // process native libraries

    Vector *links = klc->objs + ITEM_LINK;
    uint16_t link_index;
    vector_foreach(link_index, links) {
        if (link_index == 0) continue;
        KlcConst *kc = klc_get_rt_const(klc, link_index);
        _load_native(mo, kc->sval, pkg_name, klc->path);
    }

    // process code objects

    Vector *code_objs = klc->objs + ITEM_CODE;
    KlcCode *item;
    vector_foreach(item, code_objs) {
        if (!item) continue;
        kc = klc_get_rt_const(klc, item->name_index);

        // @mock: redirect same-module free-function calls to the stub by occupying
        // its local slot. The stub keeps its own module as owner so its bytecode
        // links against the correct codes/consts. Methods are handled in the class
        // loop below, where the owning class name is known.
        if (test_mode && !(item->flags & KLC_FLAGS_METH)) {
            Object *stub = _lookup_local_mock(pkg_name, NULL, kc->sval);
            if (stub) {
                kl_mo_add_func(m, kc->sval, stub);
                continue;
            }
        }

        Object *_co;
        if (item->flags & KLC_FLAGS_NATIVE) {
            _co = kl_get_native(m, kc->sval);
            if (_co) {
                ASSERT(IS_CFUNC(_co));
                CFuncObject *cfn = (CFuncObject *)_co;
                if (cfn->owner == NULL) {
                    cfn->owner = m;
                }
            } else if (item->flags & KLC_FLAGS_NATIVE_BODY) {
                // no native impl: run the koala body bytecode
                _co = kl_new_code(kc->sval, m);
                CodeObject *co = (CodeObject *)_co;
                if (item->flags & KLC_FLAGS_PUB) co->flags |= CODE_FLAG_PUB;
                if (item->flags & KLC_FLAGS_METH) co->flags |= CODE_FLAG_METH;
                co->nlocals = item->nlocals;
                co->max_call_args = item->max_call_args;
                co->start_pc = item->start_pc;
                co->num_insns = item->num_insns;
            } else {
                // body-less @native without an impl: not_impl traps
                _co = new_not_impl_func(m, kc->sval);
                ASSERT(IS_CFUNC(_co));
                CFuncObject *cfn = (CFuncObject *)_co;
                if (cfn->owner == NULL) {
                    cfn->owner = m;
                }
            }
        } else if (item->flags & KLC_FLAGS_INTRINSIC) {
            // @intrinsic has no koala body: look up the native impl, else not_impl
            _co = kl_get_native(m, kc->sval);
            if (!_co) _co = new_not_impl_func(m, kc->sval);
            ASSERT(IS_CFUNC(_co));
            CFuncObject *cfn = (CFuncObject *)_co;
            if (cfn->owner == NULL) {
                cfn->owner = m;
            }
        } else {
            _co = kl_new_code(kc->sval, m);
            CodeObject *co = (CodeObject *)_co;
            if (item->flags & KLC_FLAGS_PUB) co->flags |= CODE_FLAG_PUB;
            if (item->flags & KLC_FLAGS_METH) co->flags |= CODE_FLAG_METH;
            co->nlocals = item->nlocals;
            co->max_call_args = item->max_call_args;
            co->start_pc = item->start_pc;
            co->num_insns = item->num_insns;
        }
        kl_mo_add_func(m, kc->sval, _co);
    }

    // issue 159: declared parameter count of free functions, for the OSR entry
    // guard (jit_try_osr). Methods get theirs in the class loop below. ITEM_FUNC
    // holds every free function's metadata (lambdas are lifted into the module
    // symbol table); args slot 0 is an empty placeholder, declared params follow it.
    Vector *meta_funcs = klc->objs + ITEM_FUNC;
    KlcFunc *meta_fn;
    vector_foreach(meta_fn, meta_funcs) {
        if (!meta_fn) continue;

        // mo->funcs is dense and 0-based in ITEM_CODE order (the placeholder
        // entry is skipped above), so the 0-based code_index indexes it directly
        Object *_co = vector_get(&mo->funcs, meta_fn->code_index);
        if (!_co || !IS_CODE(_co)) continue;
        CodeObject *co = (CodeObject *)_co;

        // a @mock stub from another module may occupy the local slot: it keeps
        // its own declared params, do not overwrite them with this module's
        if (co->owner != m) continue;

        // args[0] is a reserved NULL placeholder (params are 1-based, see
        // new_func / read_funcs in klc.c); subtract it to get the param count.
        co->nargs = vector_size(&meta_fn->args) - 1;
    }

    // set local function count
    mo->num_funcs = vector_size(&mo->funcs);

    // process classes

    Vector *cls_objs = klc->objs + ITEM_CLASS;
    KlcKlass *cls;
    vector_foreach(cls, cls_objs) {
        if (!cls) continue;
        if (cls->flags & KLC_FLAGS_TRAIT) continue;

        KlcConst *kls_kc = klc_get_const(klc, cls->name_index);

        TypeObject *tp = find_tp_from_native(m, kls_kc->sval);
        int fresh_tp = (tp == NULL);
        if (!tp) {
            tp = kl_new_type(kls_kc->sval, TP_FLAGS_CLASS);
        }

        // tps slot 0 is an empty placeholder; real type parameters follow it
        if (vector_size(&cls->tps) > 1) tp->flags |= TP_FLAGS_GENERIC;

        // ASSERT(tp->flags & TP_FLAGS_CLASS);

        KlcVar *var;
        int noscan = 1;
        int nreal = 0;
        vector_foreach(var, &cls->fields) {
            if (!var) continue;
            nreal++;
            kc = klc_get_const(klc, var->name_index);
            Object *field = kl_new_field(kc->sval, 0, i__ - 1, (Object *)tp);
            kl_tp_add_field(tp, kc->sval, field);
            /* mangled scalar letters only; 'u'(str) and 'o'(any) can hold a reference */
            kc = klc_get_const(klc, var->type_index);
            const char *ts = kc->sval;
            if (!(ts[0] && !ts[1] && strchr("cCsSiIjJhfdbz", ts[0]))) noscan = 0;
        }

        /* @native types keep references in C-side storage, so only fresh types qualify */
        if (fresh_tp && nreal > 0 && noscan) tp->flags |= TP_FLAGS_NOSCAN;

        KlcFunc *meth;
        vector_foreach(meth, &cls->methods) {
            if (!meth) continue;
            kc = klc_get_const(klc, meth->name_index);

            // @mock: redirect this method to the stub. Overwrite the local slot so
            // same-module concrete calls (OP_CALL flg=0) and the interface table
            // (built from mo->funcs below) pick up the stub, and install it into the
            // type's method table for cross-module / name-based lookup. The stub keeps
            // its own module as owner, so we must not repoint owner to this type nor
            // require CODE_FLAG_METH (the stub is a free function with the receiver as
            // its first parameter, matching the method calling convention).
            Object *stub = NULL;
            if (test_mode) stub = _lookup_local_mock(pkg_name, kls_kc->sval, kc->sval);

            Object *_co;
            if (stub) {
                vector_set(&mo->funcs, meth->code_index, &stub);
                _co = stub;
            } else {
                _co = vector_get(&mo->funcs, meth->code_index);
                ASSERT(_co);
                if (IS_CODE(_co)) {
                    CodeObject *co = (CodeObject *)_co;
                    co->owner = (Object *)tp;
                    // args[0] is a reserved NULL placeholder (params are 1-based);
                    // subtract it to get the declared parameter count.
                    co->nargs = vector_size(&meth->args) - 1;
                    ASSERT(co->flags & CODE_FLAG_METH);
                } else {
                    ASSERT(IS_CFUNC(_co));
                    CFuncObject *cfn = (CFuncObject *)_co;
                    cfn->owner = (Object *)tp;
                    if (meth->flags & KLC_FLAGS_STATIC) cfn->is_static = 1;
                }
            }
            kl_tp_add_method(tp, kc->sval, meth->slot_id, _co);
        }

        KlcIntfEntry *intf_entry;
        vector_foreach(intf_entry, &cls->intf_table) {
            if (!intf_entry) continue;

            IntfTable itable;
            kc = klc_get_const(klc, intf_entry->name_index);
            itable.name = atom(kc->sval);
            itable.num_funcs = vector_size(&intf_entry->methods);
            itable.num_parents = vector_size(&intf_entry->parents);
            itable.methods = malloc(sizeof(Object *) * itable.num_funcs);
            itable.parents = malloc(sizeof(IntfTable *) * itable.num_parents);
            itable.tp = tp;

            uint16_t _idx = 0;
            vector_foreach(_idx, &intf_entry->methods) {
                if (_idx > 0x8000u) {
                    log_warn(
                        "[_load_module] class '%s' does not implement method '%s' of interface "
                        "'%s'",
                        tp->name, kc->sval, itable.name);
                    ASSERT(i__ < itable.num_funcs);
                    _idx -= 0x8000u;
                    KlcConst *fn_kc = klc_get_rt_const(klc, _idx);
                    itable.methods[i__] =
                        new_not_impl_trait_func(kls_kc->sval, kc->sval, fn_kc->sval, m);
                    continue;
                }

                Object *co = vector_get(&mo->funcs, _idx);
                ASSERT(co);
                // CodeObject *co_obj = (CodeObject *)co;
                // ASSERT(co_obj->flags & CODE_FLAG_METH);
                ASSERT(i__ < itable.num_funcs);
                itable.methods[i__] = co;
            }

            vector_push_back(&tp->itables, &itable);
        }

        vector_foreach(intf_entry, &cls->intf_table) {
            if (!intf_entry) continue;

            IntfTable *itable = vector_get_ptr(&tp->itables, i__ - 1);

            uint16_t _idx = 0;
            vector_foreach(_idx, &intf_entry->parents) {
                IntfTable *parent = vector_get_ptr(&tp->itables, _idx);
                ASSERT(parent);
                ASSERT(i__ < itable->num_parents);
                itable->parents[i__] = parent;
            }
        }

        tp->flags |= TP_FLAGS_READY;

        kl_mo_add_type(m, tp);
    }

    // set the number of local classes in the module
    mo->num_klasses = vector_size(&mo->types);

    // process test functions

    Vector *func_objs = klc->objs + ITEM_FUNC;
    if (vector_size(func_objs) > 1) {
        // slot 0 is reserved for null.
        KlcFunc *fn_item;
        vector_foreach(fn_item, func_objs) {
            if (!fn_item) continue;
            KlcAnnot *ann = vector_get(&fn_item->anns, 1);
            if (!ann) continue;
            char *_name = klc_get_str(klc, ann->name_index);

            if (!strcmp(_name, "mock")) {
                // Register the stub into the global mock registry. Like test/skip/bench,
                // collection is unconditional; the stub is only *activated* in test mode
                // when a module under test is loaded (definition-side substitution). This
                // must run before this module's resolve_import cascades into loading those
                // modules, so their local slots / symbol / method tables get the stub.
                char *target = klc_get_str(klc, ann->value_index);
                Object *stub = vector_get(&mo->funcs, fn_item->code_index);
                if (target && stub && IS_CODE(stub)) _register_mock_target(target, stub);
                continue;
            }

            if (strcmp(_name, "test") && strcmp(_name, "should_panic") && strcmp(_name, "skip") &&
                strcmp(_name, "bench"))
                continue;
            Object *_co = vector_get(&mo->funcs, fn_item->code_index);
            ASSERT(_co && IS_CODE(_co));

            TestCase test_case = { 0 };
            test_case.name = klc_get_str(klc, fn_item->name_index);
            test_case.co = _co;

            if (!strcmp(_name, "should_panic")) {
                test_case.expect_panic = 1;
                log_info("test '%s' expects panic", _name);
                test_case.msg = klc_get_str(klc, ann->value_index);
            } else if (!strcmp(_name, "skip")) {
                test_case.skipped = 1;
            } else if (!strcmp(_name, "bench")) {
                test_case.is_bench = 1;
                test_case.bench_config = malloc(sizeof(BenchConfig));
                test_case.bench_config->warmup = 0;
                test_case.bench_config->runs = 1;
                // parse params from ann->params
                KlcAnnotParam *param;
                vector_foreach(param, &ann->params) {
                    char *key = klc_get_str(klc, param->key_index);
                    if (!strcmp(key, "warmup") && param->which == 1) {
                        test_case.bench_config->warmup = (int)param->ival;
                    } else if (!strcmp(key, "runs") && param->which == 1) {
                        test_case.bench_config->runs = (int)param->ival;
                    }
                }
            }

            kl_mo_add_test(m, &test_case);
        }
    }

    // process lineinfo for testing(traceback)

    Vector *lineinfos = klc->objs + ITEM_LINEINFO;
    KlcLineInfo *_line;
    vector_foreach(_line, lineinfos) {
        if (!_line) continue;
        // handle lineinfo as needed for testing(traceback)
        LineInfo line;
        line.pc = _line->pc;
        line.filename = klc_get_str(klc, _line->name_index);
        line.lineno = _line->line;
        vector_push_back(&mo->lineinfos, &line);
        // printf("  PC: %u, File \"%s\", line %d\n", line.pc, line.filename, line.lineno);
    }

    // process inlined sites for traceback

    KlcInlineSite *_site;
    vector_foreach(_site, klc->objs + ITEM_INLINE_SITE) {
        if (!_site) continue;
        InlineSite site;
        site.funcname = klc_get_str(klc, _site->func_index);
        site.filename = _site->file_index ? klc_get_str(klc, _site->file_index) : NULL;
        site.lineno = _site->line;
        site.parent = _site->parent;
        vector_push_back(&mo->inline_sites, &site);
    }

    KlcInlinePc *_ipc;
    vector_foreach(_ipc, klc->objs + ITEM_INLINE_PC) {
        if (!_ipc) continue;
        InlinePc ipc = { .pc = _ipc->pc, .site = _ipc->site };
        vector_push_back(&mo->inline_pcs, &ipc);
    }

    // process local names for the debugger (debug profile only, -g):
    // attach each name to its CodeObject, the slot is stable (no register reuse)

    Vector *local_names = klc->objs + ITEM_LOCAL_NAME;
    KlcLocalName *_ln;
    vector_foreach(_ln, local_names) {
        if (!_ln) continue;

        // mo->funcs is dense and 0-based in ITEM_CODE order (the placeholder
        // entry is skipped), so the 0-based code_index indexes it directly
        Object *_co = vector_get(&mo->funcs, _ln->code_index);
        if (!_co || !IS_CODE(_co)) continue;
        CodeObject *co = (CodeObject *)_co;

        // a @mock stub from another module may occupy the local slot: its
        // locals have their own layout, this module's name table does not
        // apply (a method's owner is its class, not a module, so it passes)
        if (IS_MODULE(co->owner) && co->owner != (Object *)m) continue;

        LocalName ln;
        ln.name = klc_get_str(klc, _ln->name_index);
        ln.slot = _ln->slot;
        vector_push_back(&co->local_names, &ln);
    }

    // process global variables

    Vector *globals = klc->objs + ITEM_VAR;
    mo->num_values = vector_size(globals) - 1;
    ASSERT(mo->num_values >= 0);
    KlcVar *var;
    vector_foreach(var, globals) {
        if (!var) continue;
        kc = klc_get_const(klc, var->name_index);
        Object *val = kl_new_global(kc->sval, i__ - 1, m);
        vector_push_back(&mo->globals, &val);
        stbl_add_obj(&mo->symbols, kc->sval, val);
        mo->num_globals++;
    }

    // allocate global variables space

    if (mo->num_values > 0) {
        mo->values = malloc(sizeof(TValue) * mo->num_values);
        for (uint32_t i = 0; i < mo->num_values; i++) {
            mo->values[i] = nil_value;
        }
    }

    // resolve imports
    resolve_import(m);

    mo->flags |= MOD_FLAGS_READY;

    free_klc_file(klc);
    return m;
}

static int isdotklc(char *filename)
{
    char *dot = strrchr(filename, '.');
    if (dot == NULL || strlen(dot) != 4) return 0;
    if (dot[1] == 'k' && dot[2] == 'l' && dot[3] == 'c') return 1;
    return 0;
}

static void kl_run_init(Object *_m)
{
    ModuleObject *m = (ModuleObject *)_m;

    if (!m->__init__) return;

    TValue val = kl_call_code(m->__init__, NULL, 0);
    if (is_error(&val)) {
        Object *exc = pop_exc();
        ASSERT(exc);
        print_exc_and_free(exc);
        /* remembered for the exit status: the launcher reports 254 */
        _init_failed = 1;
    }
}

Object *kl_load_module(char *path)
{
    Object *m = _find_module(path);
    if (m) return m;

    if (path[0] == '/') {
        log_info("loading module '%s'", path);
        m = _load_module(path);
        goto done;
    }

    char *koala_path = getenv("KOALA_PATH");
    if (!koala_path) {
        log_info("KOALA_PATH is not set");
        m = _load_module(path);
        goto done;
    }

    log_info("KOALA_PATH: %s", koala_path);

    BUF(buf);
    char *prefix = NULL;
    int count = str_sep(&koala_path, ':', &prefix);
    while (count > 0) {
        buf_write_nstr(&buf, prefix, count);
        // append a separator if the prefix has no trailing slash
        if (prefix[count - 1] != '/') buf_write_char(&buf, '/');
        buf_write_str(&buf, path);
        if (!isdotklc(path)) buf_write_str(&buf, ".klc");
        m = _load_module(BUF_STR(buf));
        if (m) {
            log_info("found package '%s' in KOALA_PATH: %s", path, prefix);
            break;
        }

        RESET_BUF(buf);
        count = str_sep(&koala_path, ':', &prefix);
    }

    FINI_BUF(buf);

done:
    ModuleObject *mo = (ModuleObject *)m;
    if (mo && mo->__init__) {
        log_info("initializing module '%s'", path);
        kl_run_init(m);
    }
    return m;
}

#ifdef __cplusplus
}
#endif
