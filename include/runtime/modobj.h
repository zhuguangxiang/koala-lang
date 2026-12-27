/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_MODULE_H_
#define _KOALA_MODULE_H_

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _ModuleDef {
    /* module path */
    char *path;
    /* extended state size */
    int size;
    /* global variables */
    int nvars;
    /* global functions */
    MethodDef *funcs;
    /* types */
    TypeObject **types;
} ModuleDef;

#define MOD_FLAGS_READY (1 << 0)

typedef struct _ModuleObject {
    OBJECT_HEAD

    /* hot zone */
    uint32_t *codes;     // code base
    uint32_t num_codes;  // number of codes
    uint32_t num_values; // number of global values
    TValue *values;      // global values
    Vector funcs;        // functions used of this
    Vector globals;      // vars used in this module
    Vector const_pool;   // constant pool
    Vector import_table; // import table(wasm)

    /* cold zone */
    Object *__init__; // init func of koala
    Object *main;     // main func of koala

    Vector types; // types used in this module

    int num_klasses; // number of local classes in the module
    int num_funcs;   // number of local functions in the module
    int num_globals; // number of local global variables in the module
    int flags;       // module flags (e.g., MOD_FLAGS_READY)

    HashMap symbols; // symbols for exported map
    char *path;      // module path

    /* native so */
    Vector libs;

    /* test cases of this module */
    Vector tests;

    /* line information for testing(traceback) */
    Vector lineinfos; // ordered by pc

    /* inlined sites for the traceback of the inlined frames */
    Vector inline_sites; // InlineSite, site index i is at i - 1
    Vector inline_pcs;   // ordered by pc
} ModuleObject;

typedef enum {
    IMPORT_KIND_FUNC,   /* free function */
    IMPORT_KIND_GLOBAL, /* global variable */
    IMPORT_KIND_TYPE,   /* type object */
    IMPORT_KIND_METHOD  /* method of a type (slot-based) */
} ImportKind;

typedef struct _ImportEntry {
    ImportKind kind; /* what this import represents */
    char *path;      /* module path string */
    char *kls;       /* class name string */
    char *name;      /* symbol name string */
    void *address;   /* resolved runtime address */
    int slot_index;  /* slot index for globals/types/funcs */
} ImportEntry;

// Line info structure for debugging and traceback purposes
typedef struct _LineInfo {
    uint32_t pc;     // program counter(increasing order in lineinfos vector)
    char *filename;  // source file name
    uint32_t lineno; // line number in the source file
} LineInfo;

// A call site of an inlined function
typedef struct _InlineSite {
    char *funcname;  // name of the inlined function
    char *filename;  // location of the call, NULL if no lineinfo
    uint32_t lineno; // line number of the call
    uint32_t parent; // site of the call itself, 0 if the call is in the real function
} InlineSite;

// The inlined site of the instructions from pc, 0 if not inlined
typedef struct _InlinePc {
    uint32_t pc;
    uint32_t site;
} InlinePc;

extern TypeObject module_type;

#define IS_MODULE(ob) IS_TYPE((ob), &module_type)

typedef struct _BenchConfig {
    int warmup;
    int runs;
} BenchConfig;

typedef struct _TestCase {
    char *name;
    Object *co;
    int expect_panic;
    char *msg;
    long long elapsed_ns;
    int passed;
    int skipped;
    int is_bench;
    BenchConfig *bench_config;
    Vector bench_times; // store each run's elapsed time in ns
    Object *exc;
} TestCase;

Object *kl_new_module(char *path);
#define kl_mo_path(m) (((ModuleObject *)(m))->path)
void kl_mo_set_code(Object *_m, uint32_t *insns, size_t n);
int kl_mo_add_func(Object *_m, char *name, Object *obj);
int kl_mo_add_test(Object *_m, TestCase *test_case);
int kl_mo_add_type(Object *_m, TypeObject *tp);
int kl_mo_add_const(Object *_m, TValue *val);
int kl_mo_add_str(Object *_m, char *s, int len);
int kl_mo_add_bytes(Object *_m, char *s, int len);
int kl_mo_add_tuple(Object *_m, Vector *list);
int kl_mo_add_range(Object *_m, Vector *list);
int kl_mo_add_slice(Object *_m, Vector *list);
int kl_mo_add_int(Object *_m, int64_t k, int type_info);
int kl_mo_add_uint(Object *_m, uint64_t k, int type_info);
int kl_mo_add_float(Object *_m, double k, int type_info);
int kl_mo_add_bool(Object *_m, int v);
int kl_mo_add_none(Object *_m);
int kl_mo_add_list(Object *_m, Vector *list);
int kl_mo_add_dict(Object *_m, Vector *list);
int kl_mo_add_import(Object *_m, ImportKind kind, char *path, char *kls, char *name,
                     int slot_index);
Object *kl_mo_find(Object *_m, char *name);
/* True when fn is one of the module's OWN functions: it sits in funcs[0..num_funcs).
 * Imported functions are appended at index >= num_funcs by resolve_import. */
int kl_mo_is_local_func(Object *_m, Object *fn);

void kl_init_module_stbl(void);
void kl_fini_module_stbl(void);
Object *kl_find_module(char *path);
/* visit every loaded module; the visitor returns non-zero to stop early */
void kl_foreach_module(int (*visit)(Object *, void *), void *ud);
Object *kl_load_module(char *path);
/* non-zero when a 'link' library failed to load: the launcher must not run the module */
int kl_has_load_error(void);
/* non-zero when a module's top-level code (__init__) raised an uncaught error */
int kl_has_init_error(void);

/* Spawn the first G, a G like any other: it loads std/builtin and path, then
 * runs body on the module ("run" or "test" in messages); the calling pthread
 * schedules until no G is alive. Returns the status of body, -1 if loading
 * failed
 */
int kl_run_first_g(char *path, char *verb, int (*body)(Object *m));
void kl_dump_module(Object *m);

/* global mock registry ("pkg::name" or "pkg::Class::method" -> stub object),
 * populated at load time and consulted only in test mode */
void kl_init_mock_stbl(void);
void kl_fini_mock_stbl(void);
void kl_mock_register(char *key, Object *stub);
Object *kl_mock_lookup(char *key);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_MODULE_H_ */
