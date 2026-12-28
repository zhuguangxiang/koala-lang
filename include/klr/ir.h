/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_IR_H_
#define _KOALA_IR_H_

#include <string.h>
#include "hashmap.h"
#include "list.h"
#include "loc.h"
#include "opcode_only.h"
#include "typespec.h"
#include "vector.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A call site of an inlined function, for the traceback of the inlined frames */
typedef struct _KlrInlineSite {
    // name of the inlined function, as the runtime names it, e.g. 'Box$get'
    char *func_name;
    // location of the call, in the caller
    char *filename;
    Loc loc;
    // the site of the call itself, NULL if the call is in the real function
    struct _KlrInlineSite *parent;
    // index in the klc file, 0 if not written yet
    uint32_t klc_index;
} KlrInlineSite;

/* AST Loc saved in IR for reporting errors */
typedef struct _KlrLocInfo {
    char *filename;
    Loc loc;
    // not NULL if the instruction is inlined
    KlrInlineSite *inlined_at;
} KlrLocInfo;

typedef enum _KlrValueKind {
    KLR_VALUE_NONE,
    KLR_VALUE_CONST,
    KLR_VALUE_GLOBAL,
    KLR_VALUE_FUNC,
    KLR_VALUE_BLOCK,
    KLR_VALUE_PARAM,
    KLR_VALUE_INSN,
    KLR_VALUE_KLASS,
    KLR_VALUE_FIELD,
    KLR_VALUE_TRAIT,
    KLR_VALUE_INTF,
    KLR_VALUE_EXT_MODULE,
    KLR_VALUE_EXT_GLOBAL,
    KLR_VALUE_EXT_FUNC,
    KLR_VALUE_EXT_KLASS,
    KLR_VALUE_EXT_TRAIT,
    KLR_VALUE_EXT_INTF,
    KLR_VALUE_INDEX,
    KLR_VALUE_MAX,
} KlrValueKind;

// 'print_name' is final printed name.
// The 'tag' and 'name' are used to generate 'print_name'.

/* clang-format off */
#define KLR_VALUE_HEAD      \
    KlrValueKind kind;      \
    /* value type */        \
    TypeSpec *ts;           \
    /* list of all Uses */  \
    List use_list;          \
    /* list of all defs */  \
    List def_list;          \
    /* use count */         \
    int use_count;          \
    /* def count */         \
    int def_count;          \
    /* virtual register */  \
    int vreg;               \
    /* tag */               \
    int tag;                \
    /* name */              \
    char *name;             \
    /* print name */        \
    char print_name[64];    \
    /* error reporting */   \
    KlrLocInfo loc;         \
    /* error flag */        \
    int error;
/* clang-format on */

typedef struct _KlrValue {
    KLR_VALUE_HEAD
} KlrValue;

/*
 * No IR value carries an enum type: an enum is an int64 at run time. klr_lower_type() lowers a type
 * from the front-end into the type used by the IR:
 *
 *   A            -> int64
 *   A?           -> int64?
 *   list[A]      -> list[int64]     (a generic instance with an enum type argument)
 *   Foo[A?]      -> Foo[int64?]
 *
 * Any other type is returned as is. Apply it where a type from the AST/symbols enters the IR.
 */
TypeSpec *klr_lower_type(TypeSpec *ts);

#define INIT_KLR_VALUE(val, _kind, _ts, _name) \
    (val)->kind = (_kind); \
    (val)->ts = (_ts); \
    init_list(&(val)->use_list); \
    init_list(&(val)->def_list); \
    (val)->use_count = 0; \
    (val)->def_count = 0; \
    (val)->vreg = -1; \
    (val)->tag = -1; \
    (val)->name = _name ? _name : "";

typedef enum _KlrConstKind {
    CONST_NONE = 1,
    CONST_INT,
    CONST_UINT,
    CONST_FLT,
    CONST_BFLT16,
    CONST_BOOL,
    CONST_STR,
    CONST_BYTES,
    CONST_TUPLE,
    CONST_RANGE,
    CONST_SLICE,
} KlrConstKind;

static inline int klr_const_is_float(int which)
{
    return which == CONST_FLT || which == CONST_BFLT16;
}

/* literal constant */
typedef struct _KlrConst {
    KLR_VALUE_HEAD
    HashMapEntry hnode;

    int spec_tag;
#define TAG_BOOL_FALSE     0
#define TAG_BOOL_TRUE      1
#define TAG_NONE           2
#define TAG_FLOAT_POS_ZERO 3
#define TAG_FLOAT_NEG_ZERO 4
#define TAG_FLOAT_NAN      5
#define TAG_FLOAT_POS_INF  6
#define TAG_FLOAT_NEG_INF  7

    KlrConstKind which;

    int len;
    union {
        uint64_t ival;
        double fval;
        int bval;
        char *sval;
        Vector *list;
    };
} KlrConst;

/* global/field variable */
typedef struct {
    KLR_VALUE_HEAD
    int mutable;
    int konst;
    int index;
    KlrConst *kval;
} KlrGlobal, KlrField;

/* function parameter */
typedef struct _KlrParam {
    KLR_VALUE_HEAD

    /* escape verdict (KlrEscape), filled by kl_escape_pass, conservative default */
    int escape;

    /* '@noesc' summary: the native impl only reads this parameter, never stores
       or returns it, so a call site need not raise the matching argument */
    int noescape;
} KlrParam;

struct _KlrKlass;

/* function */
typedef struct _KlrFunc {
    KLR_VALUE_HEAD

    /* basic block tag */
    int bb_tag;

    /* flag: true if this function contains a tail call instruction */
    int has_tailcall;

    /* flag: true if the function must be called, never inlined: a @native/@intrinsic
     * function without a koala body, or a @noline function */
    int no_inline;

    /* flag: true if a @native/@intrinsic function whose real impl may live in the
     * runtime; escape verdicts of its params come from '@noesc' or the type-based
     * default, never from the koala body */
    int opaque;

    /* max number of call arguments in this function */
    int max_call_args;

    /* number of local variables used in this function */
    int nlocals;

    /* basic block list */
    List bb_list;
    /* all edges */
    List edge_list;

    /* self */
    KlrValue *self;

    /* params(value, use only) */
    Vector params;

    /* function prototype */
    TypeSpec *proto;

    /* start basic block */
    struct _KlrBasicBlock *sbb;
    /* end basic block */
    struct _KlrBasicBlock *ebb;

    /* module pointer */
    struct _KlrModule *module;

    /* klass pointer */
    struct _KlrKlass *klass;

    /* link to module/klass */
    List mlink;

    /* dominator tree built by the domtree pass (--unroll), NULL if not built */
    struct _KlrDomTree *domtree;

    /* times for domtree construction */
    int domtree_times;

    /* backend-private pointer */
    void *mach;
} KlrFunc;

/* basic block */
typedef struct _KlrBasicBlock {
    KLR_VALUE_HEAD

    /* linked in KlrFunc */
    List link;

    /* ->KlrFunc(parent) */
    KlrFunc *func;

    /* number of instructions */
    int num_insns;

    /* instructions */
    List insn_list;

    /* block visited flag */
    int visited;

    /* number of in-edges */
    int num_inedges;
    /* number of out-edges */
    int num_outedges;

    /* in edges(predecessors) */
    List in_edges;
    /* out edges(successors) */
    List out_edges;

    /* phi current def map */
    HashMap current_defs;

    /* optimization/register allocation related */

    /* local variable map(DSE used) */
    HashMap local_var_map;

    /**
     * The position of this block in the Reverse Post-Order (RPO) sequence.
     * Used for back-edge detection: if (target->index <= current->index),
     * it's a loop back-edge.
     */
    int index;

    /**
     * The linear position (pos) of the FIRST instruction in this block.
     * Used as the starting anchor for live interval backward scanning.
     */
    int first_pos;

    /**
     * The linear position (pos) of the LAST instruction in this block.
     * Crucial for determining if a value is live-out of this block.
     */
    int last_pos;

    /**
     * Flag: True if this block is the entry point (header) of a loop.
     * Identified when a predecessor is a back-edge (index >= header->index).
     */
    int is_loop_header;

    /**
     * Flag: True if this block ends with a jump to an earlier block in RPO.
     * This marks the "latch" or "exit" point of a loop body.
     */
    int has_back_edge;

    /* node index in the last built KlrDomTree, see domtree.h */
    int dom_index;

    /* the header of a partially unrolled loop, not unrolled again */
    int unrolled;

    /* backend-private pointer */
    void *mach;
} KlrBasicBlock;

/* edge between basic blocks */
typedef struct _KlrEdge {
    /* linked in KlrFunc */
    List link;

    /* src block */
    KlrBasicBlock *src;
    /* add to src block */
    List out_link;

    /* dest block */
    KlrBasicBlock *dst;
    /* add to dest block */
    List in_link;

    /* edge visited flag */
    int visited;
} KlrEdge;

/* module(translation basic unit) */
typedef struct _KlrModule {
    /* module name */
    char *name;
    /* global variables */
    Vector globals;
    /*
    number of non-const global variables(var/let)
    const globals do not have slots. var/let globals have slots, and from index is zero.
    */
    int num_globals;
    /* functions */
    List func_list;
    /* external modules */
    Vector ext_modules;
    /* __init__ function */
    KlrFunc *init;
    /* klasses */
    Vector klasses;
    /* traits */
    Vector traits;
    /* constant map */
    HashMap consts;
    /* tuple/range/slice constants: not interned in consts, tracked so their
     * element vectors can be released by klr_destroy_module */
    Vector list_consts;
    /* constant next available index */
    int const_next;
    /* mach */
    void *mach;
    /* errors */
    int errors;
} KlrModule;

typedef struct _KlrKlass {
    KLR_VALUE_HEAD
    /* module pointer */
    KlrModule *module;
    /* class index in module */
    int index;
    /* fields */
    Vector fields;
    /* methods */
    List func_list;
} KlrKlass;

typedef struct _KlrTrait {
    KLR_VALUE_HEAD
    /* module pointer */
    KlrModule *module;
    /* trait index in module */
    int index;
    /* interfaces */
    Vector intfs;
} KlrTrait;

typedef struct _KlrIntf {
    KLR_VALUE_HEAD
    /* module pointer */
    KlrModule *module;
    /* trait pointer */
    KlrTrait *trait;
    /* intf index in trait */
    int intf_index;
} KlrIntf;

typedef struct _KlrFieldInfo {
    int index;
    char *path;
    char *klass;
    char *name;
    TypeSpec *ts;
} KlrFieldInfo;

/* external symbol */

typedef struct _KlrExtModule {
    KLR_VALUE_HEAD
    Vector symbols;
} KlrExtModule;

typedef struct _KlrExtKlass {
    KLR_VALUE_HEAD
    KlrExtModule *module;
    Vector methods;
} KlrExtKlass;

typedef struct _KlrExtTrait {
    KLR_VALUE_HEAD
    KlrExtModule *module;
    Vector intfs;
} KlrExtTrait;

typedef struct {
    KLR_VALUE_HEAD
    KlrExtModule *module;
    KlrExtKlass *klass;
} KlrExtGlobal;

typedef struct _KlrExtFunc {
    KLR_VALUE_HEAD
    KlrExtModule *module;
    KlrExtKlass *klass;
    TypeSpec *proto;
    /* '@noesc' summary: bit i set => parameter i is only read by the native impl.
       Carried across modules so an imported native keeps its escape summary. */
    uint64_t noesc_mask;
} KlrExtFunc;

typedef struct _KlrExtIntf {
    KLR_VALUE_HEAD
    KlrExtModule *module;
    KlrExtTrait *trait;
    /* intf index in trait */
    int intf_index;
} KlrExtIntf;

typedef struct _KlrIndexInfo {
    KLR_VALUE_HEAD
    KlrValue *obj;
    KlrValue *index;
    int which;
#define KLR_SEQ_SET   1
#define KLR_SLICE_SET 2
} KlrIndexInfo;

/* def-use */
typedef struct _KlrUse {
    /* def-value(use_list) */
    KlrValue *ref;
    /* link in use_list */
    List use_link;

    /* back point to insn */
    struct _KlrInsn *insn;
    /* back point to oper */
    struct _KlrOper *oper;

    /* true if this is a write(Def), false if it is a read(Use) */
    int is_def;
} KlrUse;

/* operand */
typedef struct _KlrOper {
    KlrUse use;
} KlrOper;

/* flatten operand */
typedef struct _KlrRawOper {
    enum {
        RAW_OPER_NONE,
        RAW_OPER_REG,
        RAW_OPER_IMM,
        RAW_OPER_CONST, // cp index
        RAW_OPER_BLOCK, // block pointer
        RAW_OPER_FUNC,
    } kind;
    union {
        int vreg;
        int imm;
        int index; /* const/global index */
        void *ptr; /* block/func pointer */
    };
} KlrRawOper;

#define KLR_INSN_FLAGS_CONST 1
#define KLR_INSN_FLAGS_DEAD  2
/* phi only, used in trivial phi elimination: a bit of its own, not CONST | DEAD */
#define KLR_INSN_FLAGS_VISITED 32
/*
 * An unwrapping 'move %n T, %v T?'(if-let) was propagated into this insn, so its
 * 'T?' operands are known to be non-null and are seen as 'T'.
 * Only 'move' and nil-compare may take a 'T?' as is.
 */
#define KLR_INSN_FLAGS_UNWRAPPED 4

/* The forced unwrap of a nil value is warned, only once. */
#define KLR_INSN_FLAGS_NIL_WARNED 8

/* Cloned by inlining or unrolling: a constant operand may come from an argument or a loop
 * counter, which is a variable for the language, so an invalid constant cast or shift count is
 * left to the runtime, not reported. */
#define KLR_INSN_FLAGS_INLINED 16

/* instruction */
typedef struct _KlrInsn {
    KLR_VALUE_HEAD

    /* opcode */
    OpCode code;

    /**
     * Linear position (coordinate) in the RPO sequence.
     * Serves as the time-axis for Live Interval analysis [start, end].
     */
    int pos;

    /* instruction flags */
    int flags;

    /* number of arguments for OP_CALL */
    int num_args;

    /* filled phi parameter index */
    int filled;

    /* phi predecessors */
    KlrBasicBlock **phi_preds;

    /* link in bb */
    List bb_link;
    /* ->bb */
    KlrBasicBlock *bb;

    int fixedslot;
    int slotindex;

    int cast_flag;

    /* phi name index */
    int phi_index;

    /* the original variable whose SSA versions are merged by this phi */
    KlrValue *target;

    /* target type for 'is' and 'as' instructions */
    TypeSpec *target_ts;

    /* target extern(path.name) for 'is' and 'as' instructions */
    char *target_path;
    char *target_name;

    /* target local KlrValue of 'is' and 'as' instructions */
    KlrValue *target_kls;

    /* type args with type variables of a call to a generic func, which a specialized clone of
       the calling generic func routes with its concrete type args */
    Vector *tp_args;

    /* Raw operands for MachInsn */
    KlrRawOper raws[3];

    /*
     * escape verdict (KlrEscape) of an allocation site (OP_NEW, OP_BUILD_TUPLE),
     * filled by kl_escape_pass, conservative default
     */
    int escape;

    /* number of operands */
    int num_opers;
    /* operands */
    KlrOper opers[0];
} KlrInsn;

/* instruction builder */
typedef struct _KlrBuilder {
    KlrBasicBlock *bb;
    List *it;
} KlrBuilder;

/* APIs */

/* <1> literal constants */
KlrValue *klr_const_int(uint64_t val, TypeSpec *ts, KlrModule *m);
KlrValue *klr_const_uint(uint64_t val, TypeSpec *ts, KlrModule *m);
KlrValue *klr_const_float(double val, TypeSpec *ts, KlrModule *m);
KlrValue *klr_const_bool(int val, KlrModule *m);
KlrValue *klr_const_str(char *s, int len, KlrModule *m);
KlrValue *klr_const_bytes(char *s, int len, KlrModule *m);
KlrValue *klr_const_tuple(KlrValue **items, int size, TypeSpec *ts, KlrModule *m);
KlrValue *klr_const_none(KlrModule *m);
KlrValue *klr_const_range(KlrValue **args, TypeSpec *ts, KlrModule *m);
KlrValue *klr_const_slice(KlrValue **args, TypeSpec *ts, KlrModule *m);

static inline int klr_is_const(KlrValue *val)
{
    if (val->kind == KLR_VALUE_CONST) return 1;
    return 0;
}

static inline int klr_is_const_none(KlrValue *val)
{
    if (klr_is_const(val) && ((KlrConst *)val)->which == CONST_NONE) return 1;
    return 0;
}

static inline int klr_is_insn(KlrValue *val)
{
    if (val->kind == KLR_VALUE_INSN) return 1;
    return 0;
}

static inline int klr_is_call(KlrValue *val)
{
    if (!klr_is_insn(val)) return 0;

    KlrInsn *insn = (KlrInsn *)val;
    return (insn->code == OP_CALL) || (insn->code == OP_IR_CALL);
}

static inline int klr_is_local(KlrValue *val)
{
    if (!klr_is_insn(val)) return 0;

    KlrInsn *insn = (KlrInsn *)val;
    return insn->code == OP_IR_LOCAL;
}

static inline int klr_is_param(KlrValue *val)
{
    if (val->kind == KLR_VALUE_PARAM) return 1;
    return 0;
}

static inline int klr_is_phi(KlrValue *val)
{
    if (!klr_is_insn(val)) return 0;
    KlrInsn *insn = (KlrInsn *)val;
    return insn->code == OP_IR_PHI;
}

static inline int klr_is_block(KlrValue *val)
{
    if (val->kind == KLR_VALUE_BLOCK) return 1;
    return 0;
}

static inline int klr_is_func(KlrValue *val)
{
    if (val->kind == KLR_VALUE_FUNC) return 1;
    return 0;
}

static inline int klr_is_extfunc(KlrValue *val)
{
    if (val->kind == KLR_VALUE_EXT_FUNC) return 1;
    return 0;
}

/* A function or class symbol used as a value: module-level and immutable, with
 * no definition point inside a function. Like a constant it may flow through
 * 'move' and phi operands; isel materializes it with load_func / load_type. */
static inline int klr_is_sym_const(KlrValue *val)
{
    return val->kind == KLR_VALUE_FUNC || val->kind == KLR_VALUE_EXT_FUNC ||
           val->kind == KLR_VALUE_KLASS || val->kind == KLR_VALUE_EXT_KLASS;
}

static inline int klr_is_intf(KlrValue *val)
{
    if (val->kind == KLR_VALUE_INTF) return 1;
    return 0;
}

static inline int klr_is_ext_intf(KlrValue *val)
{
    if (val->kind == KLR_VALUE_EXT_INTF) return 1;
    return 0;
}

int klr_is_immutable(KlrValue *val);

static inline int insn_is_dead(KlrInsn *insn)
{
    if (insn->flags & KLR_INSN_FLAGS_DEAD) return 1;
    return 0;
}

static inline int klr_is_global(KlrValue *val)
{
    if (val->kind == KLR_VALUE_GLOBAL) return 1;
    return 0;
}

KlrValue *klr_new_index(KlrBuilder *bldr, KlrValue *obj, KlrValue *index, int which);

/* <2> module */

KlrModule *klr_create_module(char *name);
void klr_destroy_module(KlrModule *m);

KlrValue *klr_add_func(KlrModule *m, TypeSpec *ret, TypeSpec *proto, char *name);
KlrValue *klr_func_get_param(KlrValue *val, int index);
KlrValue *klr_func_add_param(KlrValue *val, TypeSpec *ts, char *name);
int klr_func_empty(KlrFunc *fn);
void klr_delete_func(KlrModule *m, KlrFunc *fn);

#define func_foreach(fn, m_kls)    list_foreach(fn, mlink, &(m_kls)->func_list)
#define param_foreach(param, func) vector_foreach(param, &(func)->params)

KlrValue *klr_add_global(KlrModule *m, TypeSpec *ts, char *name, int mut, int konst);
KlrValue *klr_add_klass(KlrModule *m, TypeSpec *ts, char *name);
KlrValue *klr_add_field(KlrValue *klass, char *name, TypeSpec *ts);
KlrValue *klr_new_ext_field(TypeSpec *ts, char *name, int index);
KlrValue *klr_add_method(KlrKlass *kls, TypeSpec *ret, char *name);

KlrValue *klr_add_intf(KlrTrait *trait, TypeSpec *ret, char *name);
KlrValue *klr_add_trait(KlrModule *m, TypeSpec *ts, char *name);
KlrValue *klr_get_trait(KlrModule *m, char *name);

// ir doesn't check external symbol's type
KlrExtModule *klr_add_ext_module(KlrModule *m, char *path);
KlrValue *klr_add_ext_func(KlrModule *m, char *ext_m_path, TypeSpec *ret, char *name);
KlrValue *klr_add_ext_global(KlrModule *m, char *ext_m_path, TypeSpec *ts, char *name);
KlrValue *klr_add_ext_klass(KlrModule *m, char *ext_m_path, TypeSpec *ts, char *name);
KlrValue *klr_add_ext_method(KlrExtKlass *kls, TypeSpec *ret, char *name);
KlrValue *klr_add_ext_trait(KlrModule *m, char *ext_m_path, TypeSpec *ts, char *name);
KlrValue *klr_add_ext_intf(KlrExtTrait *trait, TypeSpec *ret, char *name);
/* Fill the empty interface slot `index` of `trait` (a reserved, unused one) */
KlrValue *klr_set_ext_intf(KlrExtTrait *trait, int index, TypeSpec *ret, char *name);
KlrValue *klr_get_ext_intf(KlrExtTrait *trait, char *name);

#define local_foreach(local, func) vector_foreach_ptr(local, &(func)->locals)

/* <3> basic block */

/* append a basic block to the end of a function */
KlrBasicBlock *klr_append_block(KlrValue *fn_val, char *name);

/* add a basic block after 'bb' */
KlrBasicBlock *klr_add_block(KlrBasicBlock *bb, char *name);

/* add a basic block before 'bb' */
KlrBasicBlock *klr_add_block_before(KlrBasicBlock *bb, char *name);

/* erase a basic block */
void klr_erase_block(KlrBasicBlock *bb);

/* merge src' into 'dst',
if 'dst' has only one successor of 'src' and 'src' has only one predecessor of
'dst' The caller must check the condition and 'src' is not removed.
*/
void klr_merge_block(KlrBasicBlock *dst, KlrBasicBlock *src);

/* update local variable */
int klr_update_local_var(KlrBasicBlock *bb, KlrInsn *local, KlrValue *val, KlrInsn *move);

/* clear local variable */
int klr_clear_local_var(KlrBasicBlock *bb, KlrInsn *local);

/* `local` is written: forget the vars recorded as a copy of it */
int klr_kill_local_var_copies(KlrBasicBlock *bb, KlrInsn *local);

/* get local variable */
KlrValue *klr_get_local_var(KlrBasicBlock *bb, KlrInsn *local);

/* clear all local variables */
int klr_clear_local_var_map(KlrBasicBlock *bb);

/* check block has terminator or not */
int block_has_terminator(KlrBasicBlock *bb);

/* add an edge */
void klr_link_edge(KlrBasicBlock *src, KlrBasicBlock *dst);

/* remove an edge */
void klr_remove_edge(KlrEdge *edge);

/* remove all out edges of a basic block */
void klr_remove_all_out_edges(KlrBasicBlock *bb);

/* find an edge from 'src' to 'dst' */
KlrEdge *klr_find_edge(KlrBasicBlock *src, KlrBasicBlock *dst);

/* edge-out iteration */
#define edge_out_foreach(edge, bb) list_foreach(edge, out_link, &(bb)->out_edges)

/* edge-out safe iteration */
#define edge_out_foreach_safe(edge, nxt, bb) \
    list_foreach_safe(edge, nxt, out_link, &(bb)->out_edges)

#define edge_out_foreach_reverse(edge, bb) list_foreach_reverse(edge, out_link, &(bb)->out_edges)

/* edge-in iteration */
#define edge_in_foreach(edge, bb) list_foreach(edge, in_link, &(bb)->in_edges)

/* edge-in safe iteration */
#define edge_in_foreach_safe(edge, nxt, bb) list_foreach_safe(edge, nxt, in_link, &(bb)->in_edges)

#define edge_in_foreach_reverse(edge, bb) list_foreach_reverse(edge, in_link, &(bb)->in_edges)

#define edge_out_empty(bb) list_empty(&(bb)->out_edges)
#define edge_out_first(bb) list_first(&(bb)->out_edges, KlrEdge, out_link)
#define edge_out_last(bb)  list_last(&(bb)->out_edges, KlrEdge, out_link)

#define edge_in_empty(bb) list_empty(&(bb)->in_edges)
#define edge_in_first(bb) list_first(&(bb)->in_edges, KlrEdge, in_link)
#define edge_in_last(bb)  list_last(&(bb)->in_edges, KlrEdge, in_link)

/* basic block iteration */
#define basic_block_foreach(bb, fn)           list_foreach(bb, link, &(fn)->bb_list)
#define basic_block_foreach_safe(bb, nxt, fn) list_foreach_safe(bb, nxt, link, &(fn)->bb_list)

#define bb_foreach_reverse(bb, fn) list_foreach_reverse(bb, link, &(fn)->bb_list)

#define first_basic_block(fn) list_first(&(fn)->bb_list, KlrBasicBlock, link)
#define last_basic_block(fn)  list_last(&(fn)->bb_list, KlrBasicBlock, link)

static inline int klr_get_nr_preds(KlrBasicBlock *bb)
{
    int nr_preds = 0;
    KlrEdge *edge;
    edge_in_foreach(edge, bb) {
        nr_preds++;
    }
    return nr_preds;
}

/* predecessor is empty? */
#define bb_pred_empty(bb) edge_in_empty(bb)

/* predecessor iteration */
#define bb_pred_foreach(pred, bb) \
    list_foreach_expr(e_, KlrEdge, in_link, &(bb)->in_edges, pred = e_->src)

/* entry block */
static inline KlrBasicBlock *klr_entry_block(KlrFunc *fn)
{
    ASSERT(fn->sbb->num_outedges == 1);
    KlrEdge *edge = edge_out_first(fn->sbb);
    KlrBasicBlock *entry_bb = edge->dst;
    return entry_bb;
}

static inline int klr_get_nr_succ(KlrBasicBlock *bb)
{
    int nr_succ = 0;
    KlrEdge *edge;
    edge_out_foreach(edge, bb) {
        nr_succ++;
    }
    return nr_succ;
}

/* successor is empty? */
#define bb_succ_empty(bb) edge_out_empty(bb)

/* successor iteration */
#define bb_succ_foreach(succ, bb) \
    list_foreach_expr(e_, KlrEdge, out_link, &(bb)->out_edges, succ = e_->dst)

/* <4> instructions */

void klr_append_insn(KlrBuilder *bldr, KlrInsn *insn);

void klr_erase_insn(KlrInsn *insn);

/* check an ir needs allocate register or not */
int ir_has_value(KlrInsn *insn);

/* IR: %0 = local int [immutable] */
KlrValue *klr_build_local(KlrBuilder *bldr, TypeSpec *ts, char *name);

/* IR: %0 = local float [mutable] */
KlrValue *klr_build_local_var(KlrBuilder *bldr, TypeSpec *ts, char *name);

/* IR: %0 = get_global %global */
KlrValue *klr_build_get_global(KlrBuilder *bldr, KlrValue *global);

/* IR: set_global %global, %src */
KlrValue *klr_build_set_global(KlrBuilder *bldr, KlrValue *global, KlrValue *val);

/* IR: move %dst, %src */
KlrValue *klr_build_move(KlrBuilder *bldr, KlrValue *var, KlrValue *val);

KlrValue *klr_build_binary(KlrBuilder *bldr, KlrValue *lhs, KlrValue *rhs, OpCode op, char *name,
                           const char *op_name);

/* IR: %2 int = add %0, %1 */
static inline KlrValue *klr_build_add(KlrBuilder *bldr, KlrValue *lhs, KlrValue *rhs, char *name)
{
    return klr_build_binary(bldr, lhs, rhs, OP_BINARY_ADD, name, "add");
}

/* IR: %2 int = sub %0, %1 */
static inline KlrValue *klr_build_sub(KlrBuilder *bldr, KlrValue *lhs, KlrValue *rhs, char *name)
{
    return klr_build_binary(bldr, lhs, rhs, OP_BINARY_SUB, name, "sub");
}

/* IR: %2 int = cmp %0, %1 */
KlrValue *klr_build_cmp(KlrBuilder *bldr, KlrValue *lhs, KlrValue *rhs, OpCode code, char *name);

#define klr_build_cmpeq(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_EQ, name)

#define klr_build_cmpne(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_NE, name)

#define klr_build_cmplt(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_LT, name)

#define klr_build_cmpgt(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_GT, name)

#define klr_build_cmple(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_LE, name)

#define klr_build_cmpge(bldr, lhs, rhs, name) klr_build_cmp(bldr, lhs, rhs, OP_BINARY_GE, name)

KlrValue *klr_build_unary(KlrBuilder *bldr, KlrValue *operand, OpCode op, char *name,
                          const char *op_name);

KlrValue *klr_build_select(KlrBuilder *bldr, KlrValue *cond, KlrValue *true_val,
                           KlrValue *false_val, char *name);

/* IR: br %0, %bb1, %bb2 */
void klr_build_jmp_cond(KlrBuilder *bldr, KlrValue *cond, KlrBasicBlock *_then,
                        KlrBasicBlock *_else);

/* IR: br %bb */
void klr_build_jmp(KlrBuilder *bldr, KlrBasicBlock *target);

/* IR: %0 int = call %func, %argument-list */
KlrValue *klr_build_call(KlrBuilder *bldr, KlrValue *fn, TypeSpec *ret, KlrValue **args, int nargs,
                         char *name);

/* IR: print %argument-list */
KlrValue *klr_build_print(KlrBuilder *bldr, KlrValue **args, int nargs);

/* IR: ret %var */
KlrValue *klr_build_ret(KlrBuilder *bldr, KlrValue *ret);

/* IR: ret */
KlrValue *klr_build_ret_void(KlrBuilder *bldr);

/* IR: push/push_int_imm/push_tag/push_const %var */
KlrInsn *klr_build_push(KlrBuilder *bldr, KlrValue *val, OpCode op);

/* IR: %0 = load_int_imm/load_tag/loadk %var */
KlrInsn *klr_build_load(KlrBuilder *bldr, KlrValue *var, KlrValue *val, OpCode op);

/* IR: load_func %var, @function */
KlrInsn *klr_build_load_func(KlrBuilder *bldr, KlrValue *var, KlrValue *func);

/* IR: load_type %var, @klass — load a type object as a first-class value */
KlrInsn *klr_build_load_type(KlrBuilder *bldr, KlrValue *var, KlrValue *klass);

/* add a return instruction at the end of a basic block if it doesn't have one
 */
void klr_add_last_return(KlrBasicBlock *bb);

static inline int insn_is_terminator(KlrInsn *insn)
{
    if (!insn) return 0;

    switch (insn->code) {
        case OP_RET:
        case OP_RET_VOID:
        case OP_IR_JMP_COND:
        case OP_JMP:
            return 1;
        default:
            return 0;
    }
}

/* instruction iteration */
#define insn_foreach(insn, bb) list_foreach(insn, bb_link, &(bb)->insn_list)

#define insn_foreach_safe(insn, next, bb) list_foreach_safe(insn, next, bb_link, &(bb)->insn_list)

#define insn_foreach_reverse(insn, bb) list_foreach_reverse(insn, bb_link, &(bb)->insn_list)

#define insn_foreach_reverse_safe(insn, next, bb) \
    list_foreach_reverse_safe(insn, next, bb_link, &(bb)->insn_list)

#define insn_first(bb) list_first(&(bb)->insn_list, KlrInsn, bb_link)
#define insn_last(bb)  list_last(&(bb)->insn_list, KlrInsn, bb_link)

#define insn_prev(insn, bb) list_prev(insn, bb_link, &(bb)->insn_list)
#define insn_next(insn, bb) list_next(insn, bb_link, &(bb)->insn_list)

/* def-use iteration */
#define use_foreach(use, val) list_foreach(use, use_link, &(val)->use_list)

#define use_foreach_safe(use, next, val) list_foreach_safe(use, next, use_link, &(val)->use_list)

#define use_first(val) list_first(&(val)->use_list, KlrUse, use_link)
#define use_last(val)  list_last(&(val)->use_list, KlrUse, use_link)

/* operand & use */

// clang-format off

#define oper_value(oper) ((oper)->use.ref)

#define insn_operand(insn, i) ({ \
    ASSERT((i) >= 0 && (i) < (insn)->num_opers); \
    (insn)->opers + i; \
})

#define insn_oper_value(insn, i) ({ \
    KlrOper *oper = insn_operand(insn, i); \
    oper_value(oper); \
})

/* the type of the operand, 'T?' is seen as 'T' if the insn is flagged UNWRAPPED */
#define insn_oper_ts(insn, i) ({ \
    KlrOper *oper__ = insn_operand(insn, i); \
    TypeSpec *ts__ = oper_value(oper__)->ts; \
    if ((insn)->flags & KLR_INSN_FLAGS_UNWRAPPED) { \
        if (ts__->kind == TYPE_OPTIONAL) ts__ = ts__->opt.src; \
    } \
    ts__; \
})

#define insn_oper_value_as_bb(insn, i) ({ \
    KlrOper *oper = insn_operand(insn, i); \
    KlrValue *val = oper_value(oper); \
    ASSERT(klr_is_block(val)); \
    (KlrBasicBlock *)val; \
})

/* insn->oper.use iteration */
#define insn_oper_use_foreach(_use, insn) \
    for (int i__ = 0; (i__ < (insn)->num_opers) && (_use = &(insn)->opers[i__].use, 1); i__++)

#define _insn_oper_value_foreach(val, insn, start) \
    for (int i__ = (start); (i__ < (insn)->num_opers) && (val = insn_oper_value(insn, i__), 1); i__++)

/* insn->oper.use.ref iteration */
#define insn_oper_value_foreach(val, insn) _insn_oper_value_foreach(val, insn, 0)

// clang-format on

/* replace all uses of 'def' value with 'val' value */
int replace_all_uses_with(KlrValue *val, KlrValue *def);

/* set/clear operand */
void set_operand_at(KlrInsn *insn, int i, KlrValue *val);
void set_operand(KlrOper *oper, KlrInsn *insn, KlrValue *val);
void clear_operand(KlrOper *oper);
void clear_operand_at(KlrInsn *insn, int i);

/* check value is used or not */
#define klr_is_used(val) (!list_empty(&(val)->use_list))

/* <5> printer */

/* get value printed name */
char *klr_value_name(KlrValue *val);

/* get basic block printed name */
char *klr_block_name(KlrBasicBlock *bb);

/* print a value's name */
static inline void klr_print_value_name(KlrValue *val, FILE *fp)
{
    const char *name = klr_value_name(val);
    /* a value name may embed mangled generic args, e.g. %list<j>; decode for display */
    if (strchr(name, '<')) {
        BUF(buf);
        type_spec_name_print(name, &buf);
        fprintf(fp, "%s", BUF_STR(buf));
        FINI_BUF(buf);
    } else {
        fprintf(fp, "%s", name);
    }
}

/* update tags and then print */
void update_tags(KlrFunc *fn);

/* print an instruction */
void klr_print_insn(KlrInsn *insn, FILE *fp);

/* print a function */
void klr_print_func(KlrFunc *func, FILE *fp);

/* print a module */
void klr_print_module(KlrModule *m, FILE *fp);

/* dump a module to stdout */
#define klr_dump_module(m) \
    klr_print_module(m, stdout); \
    fflush(stdout);

/* Check the IR of `fn`, see verify.c; returns the number of errors printed. */
int klr_verify_func(KlrFunc *fn);

/* Check every function of `m` after the pass `stage`, abort on an error. */
void kl_verify(KlrModule *m, const char *stage);

// clang-format off
#ifndef NOLOG
#define log_insn(insn) do { \
    klr_print_insn(insn, stderr); \
    putc('\n', stderr); \
} while (0)
#else
#define log_insn(insn) ((void)0)
#endif
// clang-format on

/* <6> instruction builder */

/* clang-format off */

/* set builder at head */
#define klr_builder_head(bldr, _bb) do { \
    (bldr)->bb = (_bb); \
    (bldr)->it = &(_bb)->insn_list; \
} while (0)

/* set builder at and */
#define klr_builder_end(bldr, _bb) do { \
    (bldr)->bb = (_bb); \
    (bldr)->it = (_bb)->insn_list.prev; \
} while (0)

/* set builder at 'insn' */
#define klr_builder_at(bldr, insn) do { \
    (bldr)->bb = (insn)->bb; \
    (bldr)->it = &(insn)->bb_link; \
} while (0)

/* set builder before 'insn' */
#define klr_builder_before(bldr, insn) do { \
    (bldr)->bb = (insn)->bb; \
    (bldr)->it = (insn)->bb_link.prev; \
} while (0)

#define insn_is(insn, x) ((insn)->code == (x))
#define insn_or(insn, a, b) (insn_is(insn, a) || insn_is(insn, b))

/* clang-format on */

/* build phi instruction */
KlrInsn *klr_build_phi(KlrBasicBlock *bb, KlrValue *var, char *name);
void klr_append_phi_operand(KlrInsn *phi, KlrValue *val, KlrBasicBlock *pred);

KlrInsn *klr_phi_grow(KlrInsn *old, int num_opers);

/* clone a phi into the head of 'bb' with 'num_opers' unset operands (SSA unrolling) */
KlrInsn *klr_clone_phi_head(KlrBasicBlock *bb, KlrInsn *orig, int num_opers);

/* create a phi at the head of 'bb' with 'num_opers' unset operands; target may be NULL */
KlrInsn *klr_new_phi_head(KlrBasicBlock *bb, TypeSpec *ts, KlrValue *target, char *name,
                          int num_opers);

void klr_build_move_before_terminator(KlrBasicBlock *bb, KlrValue *dst, KlrValue *src);

static inline void set_raw_reg(KlrRawOper *r, int vreg)
{
    r->kind = RAW_OPER_REG;
    r->vreg = vreg;
}

static inline void set_raw_imm(KlrRawOper *r, int imm)
{
    r->kind = RAW_OPER_IMM;
    r->imm = imm;
}

static inline void set_raw_const(KlrRawOper *r, int index)
{
    r->kind = RAW_OPER_CONST;
    r->index = index;
}

static inline void set_raw_block(KlrRawOper *r, KlrBasicBlock *bb)
{
    r->kind = RAW_OPER_BLOCK;
    r->ptr = bb;
}

static inline void set_raw_func(KlrRawOper *r, KlrValue *fn)
{
    r->kind = RAW_OPER_FUNC;
    r->ptr = fn;
}

/* Reverse Post Order */
void klr_build_rpo(KlrFunc *fn);

#define klr_error(ast, fmt, ...) \
    do { \
        Loc _loc = (ast)->loc; \
        printf(BOLD("%s:%d:%d: ") ERROR_PREFIX fmt "\n", (ast)->filename, _loc.line, _loc.col, \
               ##__VA_ARGS__); \
        (m)->errors++; \
    } while (0)

#define klr_warn(ast, fmt, ...) \
    do { \
        Loc _loc = (ast)->loc; \
        printf(BOLD("%s:%d:%d: ") WARN_PREFIX fmt "\n", (ast)->filename, _loc.line, _loc.col, \
               ##__VA_ARGS__); \
    } while (0)

KlrValue *klr_build_cast(KlrBuilder *bldr, KlrValue *val, TypeSpec *dst_ts, char *name);

void klr_set_loc(KlrValue *val, char *filename, Loc loc);

KlrValue *klr_build_make_intf(KlrBuilder *bldr, KlrValue *val, TypeSpec *dst_ts, int intf_index,
                              char *name);

KlrValue *klr_build_upcast_intf(KlrBuilder *bldr, KlrValue *val, TypeSpec *dst_ts, int intf_index,
                                char *name);

KlrValue *klr_build_new(KlrBuilder *bldr, KlrValue *klass, TypeSpec *ts, char *name);
KlrValue *klr_build_tuple(KlrBuilder *bldr, KlrValue **args, int nargs, TypeSpec *ts, char *name);

KlrValue *klr_build_get_field(KlrBuilder *bldr, KlrValue *obj, KlrValue *field, TypeSpec *ts,
                              char *name);
KlrValue *klr_build_set_field(KlrBuilder *bldr, KlrValue *obj, KlrValue *field, KlrValue *val);

KlrValue *klr_build_seq_get(KlrBuilder *bldr, KlrValue *obj, KlrValue *index, TypeSpec *ts,
                            char *name);
KlrValue *klr_build_seq_set(KlrBuilder *bldr, KlrValue *obj, KlrValue *index, KlrValue *val);

KlrValue *klr_build_len(KlrBuilder *bldr, KlrValue *obj, char *name);
KlrValue *klr_build_hash(KlrBuilder *bldr, KlrValue *obj, char *name);
KlrValue *klr_build_fmt(KlrBuilder *bldr, KlrValue *obj, KlrValue *fmt);
KlrValue *klr_build_str(KlrBuilder *bldr, KlrValue *obj, char *name);
KlrValue *klr_build_slice_get(KlrBuilder *bldr, KlrValue *obj, KlrValue *index, TypeSpec *ts,
                              char *name);
KlrValue *klr_build_slice_set(KlrBuilder *bldr, KlrValue *obj, KlrValue *index, KlrValue *val);
KlrValue *klr_build_is(KlrBuilder *bldr, KlrValue *val, KlrValue *kls, TypeSpec *ts, char *name);
KlrValue *klr_build_as(KlrBuilder *bldr, KlrValue *val, KlrValue *kls, TypeSpec *ts, char *name);
KlrValue *klr_build_contains(KlrBuilder *bldr, KlrValue *obj, KlrValue *val, char *name);
KlrValue *klr_build_unreachable(KlrBuilder *bldr);

KlrInsn *klr_build_clone(KlrBuilder *bldr, KlrInsn *insn, TypeSpec *ts);
void klr_init_clone_oper(KlrInsn *clone, KlrInsn *insn, int i, KlrValue *ref);
/* symbol lookups of the front-end used by klr_specialize_func() */
typedef struct _KlrSpecializeHooks {
    /* 'ts' with the type variables replaced by 'tp_args'; a generic instance (list[T]) is the
       front-end's instance type for the concrete args, as in hand-written code */
    TypeSpec *(*specialize_ts)(TypeSpec *ts, Vector *tp_args, void *ctx);
    /* the func a call to generic func 'callee' with concrete 'tp_args' is routed to, or NULL */
    KlrValue *(*resolve_call)(KlrValue *callee, Vector *tp_args, void *ctx);
    /* the callee of a call to 'intf' on a 'ts' value: the intf of trait instance 'ts', or the
       method of class 'ts' the call is devirtualized to; NULL if none */
    KlrValue *(*resolve_method)(TypeSpec *ts, KlrValue *intf, void *ctx);
    /* the intf index of trait 'trait_ts' for a make_intf of a 'ts' value, or -1 if none needed */
    int (*intf_index)(TypeSpec *ts, TypeSpec *trait_ts, void *ctx);
    void *ctx;
} KlrSpecializeHooks;

void klr_specialize_func(KlrFunc *fn, KlrFunc *new_fn, Vector *tp_args, KlrSpecializeHooks *hooks);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_IR_H_ */
