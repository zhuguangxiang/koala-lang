/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_KLC_H_
#define _KOALA_KLC_H_

#include "hashmap.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ITEM_RT_CONST    0
#define ITEM_IMPORT      1
#define ITEM_LINK        2
#define ITEM_CODE        3
#define ITEM_BYTECODE    4
#define ITEM_CONST       5
#define ITEM_VAR         6
#define ITEM_CONST_VAR   7
#define ITEM_FUNC        8
#define ITEM_CLASS       9
#define ITEM_LINEINFO    10
#define ITEM_ENUM        11
#define ITEM_INLINE_SITE 12
#define ITEM_INLINE_PC   13
#define ITEM_LOCAL_NAME  14
#define ITEM_MAX         15

typedef struct _KlcFile {
    char *path;
    char *pkg_path;
    FILE *filp;
    uint8_t magic[4];
    uint32_t version;
    uint16_t num_rt_consts;
    uint16_t pkg_path_index;
    uint8_t endian;
    uint8_t padding[3];
    HashMap map;
    Vector objs[ITEM_MAX];
} KlcFile;

typedef struct _KlcConst {
    short type;
    short sign;
    int len;
    int type_info;
    int unused;
    union {
        /* integer */
        uint64_t ival;
        /* float */
        double fval;
        /* string */
        char *sval;
        /* tuple/list/dict/set */
        void *val;
    };
} KlcConst;

#define KLC_CONST_NONE  'N'
#define KLC_CONST_INT   'i'
#define KLC_CONST_FLT   'f'
#define KLC_CONST_BF16  'F'
#define KLC_CONST_BOOL  'b'
#define KLC_CONST_ASCII 'A'
#define KLC_CONST_UTF8  'U'
#define KLC_CONST_TUPLE '('
#define KLC_CONST_LIST  '['
#define KLC_CONST_DICT  '{'
#define KLC_CONST_SET   '<'
#define KLC_CONST_RANGE 'R'
#define KLC_CONST_SLICE 'S'
#define KLC_CONST_BYTES 'B'

// object created in __init__
#define KLC_CONST_OBJECT 'O'

#define KLC_CONST_SHORT_ASCII 'a'
#define KLC_CONST_SHORT_UTF8  'u'
#define KLC_CONST_SHORT_TUPLE ')'
#define KLC_CONST_SHORT_LIST  ']'

#define KLC_FLAGS_PUB         (1 << 0)
#define KLC_FLAGS_MUT         (1 << 1)
#define KLC_FLAGS_CONST       (1 << 2)
#define KLC_FLAGS_TRAIT       (1 << 3)
#define KLC_FLAGS_METH        (1 << 4)
#define KLC_FLAGS_NATIVE      (1 << 5)
#define KLC_FLAGS_STATIC      (1 << 6)
#define KLC_FLAGS_NATIVE_BODY (1 << 7) // @native func with a koala body
#define KLC_FLAGS_INTRINSIC   (1 << 8) // @intrinsic func backed by a native impl

typedef struct _KlcVar {
    /* flags */
    uint16_t flags;
    /* ITEM_CONST */
    uint16_t name_index;
    /* ITEM_CONST */
    uint16_t type_index;
    /* ITEM_CONST */
    uint16_t const_index;
} KlcVar;

typedef struct _KlcFunc {
    /* point back to klc file */
    KlcFile *filp;
    /* flags */
    uint16_t flags;
    /* ITEM_CONST */
    uint16_t name_index;
    /* ITEM_CONST */
    uint16_t ret_type_index;
    /* code index */
    uint16_t code_index;
    /* slot id */
    int16_t slot_id;
    /* arguments */
    Vector args;
    /* type params */
    Vector tps;
    /* annotations */
    Vector anns;
} KlcFunc;

typedef struct _KlcArgument {
    /* ITEM_CONST */
    uint16_t name_index;
    /* ITEM_CONST */
    uint16_t type_index;
    /* ITEM_CONST */
    uint16_t const_index;
} KlcArgument;

typedef struct _KlcTypeParam {
    /* ITEM_CONST */
    uint16_t name_index;
    /* flags */
    uint8_t which;
    /* ITEM_CONST (default type signature, 0 = none) */
    uint16_t dfl_index;
    /* up-bounds(type_index) */
    Vector bounds;
} KlcTypeParam;

typedef struct _KlcAnnotParam {
    /* ITEM_CONST */
    uint16_t key_index;
    /* value type: 0=none, 1=int, 2=string */
    uint8_t which;
    /* int value (if which == 1) */
    int64_t ival;
    /* ITEM_CONST (if which == 2) */
    uint16_t sval_index;
} KlcAnnotParam;

typedef struct _KlcAnnot {
    /* ITEM_CONST */
    uint16_t name_index;
    /* ITEM_CONST */
    uint16_t key_index;
    /* ITEM_CONST */
    uint16_t value_index;
    /* Vector<KlcAnnotParam*> */
    Vector params;
} KlcAnnot;

typedef struct _KlcIntfEntry {
    /* ITEM_CONST(parent trait) */
    uint16_t name_index;
    /* methods */
    Vector methods;
    /* upcast parents */
    Vector parents;
} KlcIntfEntry;

typedef struct _KlcKlass {
    /* point back to klc file */
    KlcFile *filp;
    /* flags */
    uint16_t flags;
    /* ITEM_CONST */
    uint16_t name_index;
    /* type params */
    Vector tps;
    /* annotations */
    Vector anns;
    /* bases */
    Vector bases;
    /* pip */
    Vector pip;
    /* lro */
    Vector lro;
    /* fields */
    Vector fields;
    /* methods */
    Vector methods;
    /* intf entry */
    Vector intf_table;
} KlcKlass;

typedef struct _KlcEnumValue {
    uint16_t name_index;
    int64_t value;
} KlcEnumValue;

typedef struct _KlcEnum {
    uint16_t name_index;
    Vector mbrs;
} KlcEnum;

typedef struct _KlcCode {
    /* name index */
    uint16_t name_index;
    /* flags */
    uint16_t flags;
    /* number of locals */
    uint16_t nlocals;
    /* max call arguments */
    uint16_t max_call_args;
    /* code offset */
    uint32_t start_pc;
    /* number of insns */
    uint32_t num_insns;
} KlcCode;

typedef struct _KlcImport {
    /* the same as KlMachImport kind */
    uint8_t kind;
    /* ITEM_CONST(path) */
    uint16_t ns_index;
    /* ITEM_CONST(klass) */
    uint16_t kls_index;
    /* ITEM_CONST(name) */
    uint16_t sym_index;
    /* slot index */
    uint16_t slot_index;
} KlcImport;

typedef struct _KlcByteCode {
    /* size of the bytecode array in bytes */
    uint32_t size;
    /* pointer to the bytecode array */
    uint8_t *codes;
} KlcByteCode;

KlcVar *klc_add_var(KlcFile *klc, char *name, char *type, uint16_t index, int flags);

KlcFunc *klc_add_func(KlcFile *klc, char *name, char *type, int flags);
int klc_func_add_arg(KlcFunc *fn, char *name, char *type, uint16_t index);
KlcTypeParam *klc_func_add_tp(KlcFunc *fn, char *name);
int klc_func_add_ann(KlcFunc *fn, char *name, char *key, char *value);
int klc_func_add_ann_param(KlcFunc *fn, KlcAnnot *ann, char *key, int which, int64_t ival,
                           char *sval);

KlcKlass *klc_add_klass(KlcFile *klc, char *name, int flags);
KlcTypeParam *klc_klass_add_tp(KlcKlass *kls, char *name);
KlcFunc *klc_klass_add_func(KlcKlass *kls, char *name, char *ret_type, int flags);
KlcVar *klc_klass_add_field(KlcKlass *kls, char *name, char *type, int flags);
KlcIntfEntry *klc_klass_add_intf_entry(KlcKlass *kls);
KlcEnum *klc_add_enum(KlcFile *klc, char *name);
void klc_enum_add_value(KlcEnum *enm, uint16_t name_index, int64_t value);

uint16_t klc_add_none(KlcFile *klc);
uint16_t klc_add_int(KlcFile *klc, uint64_t val, int sign, int width);
uint16_t klc_add_float(KlcFile *klc, double val, int width);
uint16_t klc_add_bfp16(KlcFile *klc, double val);
uint16_t klc_add_str(KlcFile *klc, char *s, int len);
uint16_t klc_add_utf8(KlcFile *klc, char *s, int len);
uint16_t klc_add_bytes(KlcFile *klc, char *s, int len);

uint16_t klc_add_code(KlcFile *klc, char *name, int flags, uint16_t num_locals,
                      uint16_t max_call_args, uint32_t start_pc, uint32_t code_size);
KlcCode *klc_get_code(KlcFile *klc, uint16_t index);

uint16_t klc_add_rt_none(KlcFile *klc);
uint16_t klc_add_rt_bool(KlcFile *klc, int val);
uint16_t klc_add_rt_int(KlcFile *klc, uint64_t val, int sign, int width);
uint16_t klc_add_rt_float(KlcFile *klc, double val, int width);
uint16_t klc_add_rt_bfp16(KlcFile *klc, double val);
uint16_t klc_add_rt_str(KlcFile *klc, char *s, int len);
uint16_t klc_add_rt_bytes(KlcFile *klc, char *s, int len);
uint16_t klc_add_rt_tuple(KlcFile *klc, Vector *list);
uint16_t klc_add_rt_range(KlcFile *klc, Vector *list);
uint16_t klc_add_rt_list(KlcFile *klc, Vector *list);
uint16_t klc_add_rt_dict(KlcFile *klc, Vector *list);
uint16_t klc_add_rt_slice(KlcFile *klc, Vector *list);

void klc_add_import(KlcFile *klc, int kind, char *ns, char *kls, char *sym, int slot_index);
void klc_add_link(KlcFile *klc, char *path);

void klc_add_bytecodes(KlcFile *klc, uint32_t size, uint8_t *codes);

void init_klc_file(KlcFile *klc, char *path, char *pkg_path);
void fini_klc_file(KlcFile *klc);

int write_klc_file(KlcFile *klc);

KlcFile *read_klc_file(char *path, int rt);
void free_klc_file(KlcFile *klc);

KlcConst *klc_get_const(KlcFile *klc, uint16_t index);
KlcConst *klc_get_rt_const(KlcFile *klc, uint16_t index);
uint32_t klc_get_bytecodes(KlcFile *klc, uint8_t **codes);
char *klc_get_str(KlcFile *klc, uint16_t index);
char *klc_get_rt_str(KlcFile *klc, uint16_t index);

typedef struct _KlcLineInfo {
    uint32_t pc;
    uint32_t line;
    uint16_t col;
    // file name index
    uint16_t name_index;
} KlcLineInfo;

void klc_add_lineinfo(KlcFile *klc, uint32_t pc, uint32_t line, uint16_t col, char *filename);

/* A call site of an inlined function, for the traceback of the inlined frames */
typedef struct _KlcInlineSite {
    // name of the inlined function
    uint16_t func_index;
    // location of the call, in the caller, 0 if no lineinfo
    uint16_t file_index;
    uint32_t line;
    // index of the site of the call itself, 0 if the call is in the real function
    uint32_t parent;
} KlcInlineSite;

/* The inlined site of the instructions from pc, 0 if not inlined, sorted by pc */
typedef struct _KlcInlinePc {
    uint32_t pc;
    uint32_t site;
} KlcInlinePc;

uint32_t klc_add_inline_site(KlcFile *klc, char *func_name, char *filename, uint32_t line,
                             uint32_t parent);
void klc_add_inline_pc(KlcFile *klc, uint32_t pc, uint32_t site);

/*
 * A named local of a function, for the debugger of the debug profile (-g):
 * the name -> slot mapping is stable because simple RA never reuses registers
 */
typedef struct _KlcLocalName {
    // 0-based function index, same convention as KlcFunc.code_index
    // (klc_get_code takes the raw vector index: code_index + 1)
    uint16_t code_index;
    // ITEM_CONST(name)
    uint16_t name_index;
    // register slot of the local
    uint16_t slot;
} KlcLocalName;

void klc_add_local_name(KlcFile *klc, uint16_t code_index, char *name, uint16_t slot);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_KLC_H_ */
