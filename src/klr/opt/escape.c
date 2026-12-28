/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Escape analysis over the IR of a module. For every allocation site (OP_NEW, OP_BUILD_TUPLE)
 * it decides how far the object gets from the frame that created it, and records the verdict
 * in KlrInsn.escape. Nothing is rewritten: the pass only reads the IR and dumps with
 * --dump=escape.
 *
 * A verdict propagates backwards along the values an object flows into: an object moved into a
 * slot, merged by a phi, put into a tuple or read through a field escapes whenever the value
 * holding it does. The argument of a call to a function of this module takes the verdict of the
 * callee's parameter, which makes the summaries interprocedural; a callee whose body is not
 * visible (another module, an intf, a function value, a native) makes its arguments escape.
 *
 * Known limits, all of them on the conservative side:
 *   - a store into a field or an element escapes even when the container does not escape;
 *   - a value that only flows into the return value of a callee escapes;
 *   - operations that hand the object to a native or to a method this pass cannot see (identity
 *     checks, hash, len, contains, str/fmt/print, operators, intf upcasts) escape.
 */

#include "escape.h"
#include "cmd.h"
#include "mm.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _EscNode {
    HashMapEntry hnode;
    KlrValue *val;
    /* the verdict of 'val' */
    int kind;
    /* index of the first edge whose 'from' is 'val', -1 if none */
    int head;
} EscNode;

typedef struct _EscEdge {
    /* the value whose verdict propagates to 'to' */
    KlrValue *from;
    /* the value the verdict propagates to */
    KlrValue *to;
    /* the lowest verdict the edge imposes on 'to' */
    int floor;
    /* the next edge with the same 'from' */
    int next;
} EscEdge;

typedef struct _EscCtx {
    HashMap nodes;
    EscEdge *edges;
    int nedges;
    int capacity;
    /* the values whose verdict grew, in propagation order */
    Vector queue;
} EscCtx;

static int _node_equal_(void *a, void *b) { return ((EscNode *)a)->val == ((EscNode *)b)->val; }

static void _free_node_(void *entry, void *arg)
{
    (void)arg;
    mm_free(entry);
}

static EscNode *node_get(EscCtx *ctx, KlrValue *val)
{
    EscNode key = { .val = val };
    hashmap_entry_init(&key.hnode, mem_hash(&val, sizeof(void *)));
    return hashmap_get(&ctx->nodes, &key);
}

static EscNode *node_add(EscCtx *ctx, KlrValue *val)
{
    EscNode *node = mm_alloc_obj(node);
    hashmap_entry_init(&node->hnode, mem_hash(&val, sizeof(void *)));
    node->val = val;
    node->kind = KLR_ESC_NONE;
    node->head = -1;
    hashmap_put(&ctx->nodes, node);
    return node;
}

static int verdict(EscCtx *ctx, KlrValue *val)
{
    EscNode *node = node_get(ctx, val);
    return node ? node->kind : KLR_ESC_NONE;
}

/* raise the verdict of 'val' to 'kind' and queue it; 1 if it grew */
static int raise(EscCtx *ctx, KlrValue *val, int kind)
{
    EscNode *node = node_get(ctx, val);
    if (!node) node = node_add(ctx, val);
    if (node->kind >= kind) return 0;

    node->kind = kind;
    vector_push_back(&ctx->queue, &val);
    return 1;
}

/* the verdict of 'from' also becomes the verdict of 'to', but never below 'floor' */
static void add_edge(EscCtx *ctx, KlrValue *from, KlrValue *to, int floor)
{
    if (ctx->nedges == ctx->capacity) {
        ctx->capacity = ctx->capacity ? ctx->capacity * 2 : 128;
        ctx->edges = realloc(ctx->edges, sizeof(EscEdge) * ctx->capacity);
    }

    int index = ctx->nedges++;
    EscEdge *edge = &ctx->edges[index];
    edge->from = from;
    edge->to = to;
    edge->floor = floor;
    edge->next = -1;

    EscNode *node = node_get(ctx, from);
    if (!node) node = node_add(ctx, from);
    edge->next = node->head;
    node->head = index;

    /* the floor holds even while 'from' is still clean, e.g. an argument of a call */
    raise(ctx, to, floor);
}

static void propagate(EscCtx *ctx)
{
    for (int i = 0; i < vector_size(&ctx->queue); i++) {
        KlrValue *val = VECTOR_ITEMS(&ctx->queue, KlrValue *)[i];
        EscNode *node = node_get(ctx, val);
        for (int e = node->head; e >= 0; e = ctx->edges[e].next) {
            EscEdge *edge = &ctx->edges[e];
            raise(ctx, edge->to, MAX(node->kind, edge->floor));
        }
    }
}

/* can a value of this type refer to a heap object? */
int klr_type_may_ref(TypeSpec *ts)
{
    if (!ts) return 1;

    switch (ts->kind) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BFLOAT16:
        case TYPE_BOOL:
        case TYPE_ENUM:
            return 0;
        case TYPE_OPTIONAL:
            return klr_type_may_ref(ts->opt.src);
        case TYPE_UNION: {
            TypeSpec *arg;
            vector_foreach(arg, ts->union_type.args) {
                if (klr_type_may_ref(arg)) return 1;
            }
            return 0;
        }
        default:
            return 1;
    }
}

/* a value that can refer to an object the analysis tracks: a reg, a local slot or a param.
 * scalars are left out on purpose: reading an int field out of an object must not make the
 * object escape, so a verdict only ever travels through values that can hold a reference. */
static int is_tracked(KlrValue *val)
{
    if (val->kind != KLR_VALUE_INSN && val->kind != KLR_VALUE_PARAM) return 0;
    return klr_type_may_ref(val->ts);
}

/* the object 'val' flows into the result of 'insn', which then carries its verdict */
static void flow_into(EscCtx *ctx, KlrInsn *insn, KlrValue *val)
{
    KlrValue *dst = (KlrValue *)insn;
    if (!is_tracked(dst)) return;
    add_edge(ctx, dst, val, KLR_ESC_NONE);
}

/* an immutable local only defined by 'move %v, @func', e.g. 'let f = { |x int| x * 2 }' */
static KlrValue *resolve_func_value(KlrValue *val)
{
    if (!val || !klr_is_local(val)) return val;
    if (!klr_is_immutable(val) || val->def_count != 1) return val;

    KlrUse *def = list_first(&val->def_list, KlrUse, use_link);
    if (!def || !insn_is(def->insn, OP_MOVE)) return val;

    KlrValue *src = insn_oper_value(def->insn, 1);
    return (src && klr_is_func(src)) ? src : val;
}

/* the function of this module a call goes to, NULL if its body is not visible */
static KlrFunc *resolve_callee(KlrInsn *call, KlrModule *m)
{
    if (!insn_is(call, OP_IR_CALL)) return NULL;
    /* a call of a generic function with type args is routed to a clone this pass cannot find */
    if (call->tp_args) return NULL;

    KlrValue *val = resolve_func_value(insn_oper_value(call, 0));
    if (!val || !klr_is_func(val)) return NULL;

    KlrFunc *fn = (KlrFunc *)val;
    if (fn->module != m) return NULL;
    /*
     * A @native/@intrinsic function: the real impl may live in the runtime, so the
     * koala body (a fallback or an 'unreachable' stub) says nothing about the params.
     * The call site consults the '@noesc' summary instead (call_arg_is_noesc).
     */
    if (fn->opaque) return NULL;
    if (call->num_opers - 1 != vector_size(&fn->params)) return NULL;
    return fn;
}

/*
 * Whether argument operand 'i' of a call is covered by the callee's '@noesc'
 * summary (the native impl only reads it). Handles both a local declared function
 * (KlrParam.noescape) and an imported native (KlrExtFunc.noesc_mask, carried across
 * modules). Returns 0 when the callee or parameter is not resolvable.
 */
static int call_arg_is_noesc(KlrInsn *call, KlrModule *m, int i)
{
    if (!insn_is(call, OP_IR_CALL)) return 0;
    if (call->tp_args) return 0;

    KlrValue *val = resolve_func_value(insn_oper_value(call, 0));
    if (!val) return 0;

    int pi = i - 1;
    if (pi < 0) return 0;

    if (val->kind == KLR_VALUE_EXT_FUNC) {
        KlrExtFunc *ef = (KlrExtFunc *)val;
        if (pi >= 64) return 0;
        return (int)((ef->noesc_mask >> pi) & 1);
    }

    if (!klr_is_func(val)) return 0;
    KlrFunc *fn = (KlrFunc *)val;
    if (fn->module != m) return 0;
    if (pi >= vector_size(&fn->params)) return 0;

    KlrParam *param = (KlrParam *)vector_get(&fn->params, pi);
    return param && param->noescape;
}

static void classify_call_arg(EscCtx *ctx, KlrModule *m, KlrInsn *call, int i, KlrValue *val)
{
    KlrFunc *callee = resolve_callee(call, m);
    if (!callee) {
        /*
         * native/opaque callee: a '@noesc' parameter is only read by the impl, so
         * the matching argument is not forced to escape; all else stays conservative
         */
        if (call_arg_is_noesc(call, m, i)) return;
        raise(ctx, val, KLR_ESC_GLOBAL);
        return;
    }

    KlrValue *param = vector_get(&callee->params, i - 1);
    if (!param) {
        raise(ctx, val, KLR_ESC_GLOBAL);
        return;
    }

    /* the argument escapes exactly as much as the callee's parameter does */
    add_edge(ctx, param, val, KLR_ESC_NONE);
}

/* what the i-th operand of 'insn' does to the object 'val' refers to */
static void classify_oper(EscCtx *ctx, KlrModule *m, KlrInsn *insn, int i, KlrValue *val)
{
    switch (insn->code) {
        case OP_MOVE: {
            /* operand 0 defines the slot, only the source flows into it */
            if (i != 1) return;
            /* 'move %dst, %src': the slot escapes whenever anything moved into it does */
            KlrValue *dst = insn_oper_value(insn, 0);
            if (is_tracked(dst)) {
                add_edge(ctx, dst, val, KLR_ESC_NONE);
            } else {
                raise(ctx, val, KLR_ESC_GLOBAL);
            }
            return;
        }

        case OP_IR_PHI:
        case OP_BUILD_TUPLE:
        case OP_IR_CAST:
            /* the value flows into the result */
            flow_into(ctx, insn, val);
            return;

        case OP_IR_SELECT:
            if (i == 0) break; /* an object tested for truthiness */
            flow_into(ctx, insn, val);
            return;

        case OP_GET_FIELD:
        case OP_SEQ_GET:
        case OP_SEQ_GET_IMM:
        case OP_SEQ_GET_SLICE:
            /* the result reads the object, so it keeps the object alive */
            if (i == 0) {
                flow_into(ctx, insn, val);
                return;
            }
            /* the field or the index is only read */
            return;

        case OP_SET_FIELD:
        case OP_SEQ_SET:
        case OP_SEQ_SET_IMM:
        case OP_SEQ_SET_SLICE:
            if (i == 2) {
                /* stored into a field or an element: the object is in the heap now */
                raise(ctx, val, KLR_ESC_GLOBAL);
                return;
            }
            /* operand 0 is the container, which says nothing about itself */
            if (i == 0) return;
            /* operand 1 is the field or the index; a key may be kept by the container */
            break;

        case OP_GLOBAL_SET:
            if (i == 1) raise(ctx, val, KLR_ESC_GLOBAL);
            return;

        case OP_RET:
            /* the object leaves the function */
            raise(ctx, val, KLR_ESC_GLOBAL);
            return;

        case OP_LEN:
        case OP_HASH:
            /* len/hash only read the object; the result is a scalar int */
            return;

        case OP_PRINT:
            /* print only reads its arguments to format them, it never keeps them */
            return;

        case OP_IR_CALL:
        case OP_CALL:
            if (i == 0) break; /* an object called: the callee is unknown */
            classify_call_arg(ctx, m, insn, i, val);
            return;

        default:
            break;
    }

    /* anything else may hand the object to a native or to a method this pass cannot see */
    raise(ctx, val, KLR_ESC_GLOBAL);
}

static void analyze_func(EscCtx *ctx, KlrModule *m, KlrFunc *fn)
{
    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            for (int i = 0; i < insn->num_opers; i++) {
                KlrOper *oper = insn_operand(insn, i);
                /* a def operand names the slot or global written, not an object read */
                if (oper->use.is_def) continue;

                KlrValue *val = oper_value(oper);
                if (!val || !is_tracked(val)) continue;
                classify_oper(ctx, m, insn, i, val);
            }
        }
    }
}

static int is_alloc_insn(KlrInsn *insn)
{
    return insn->code == OP_NEW || insn->code == OP_BUILD_TUPLE;
}

static void record_func(EscCtx *ctx, KlrFunc *fn)
{
    KlrParam *param;
    vector_foreach(param, &fn->params) {
        KlrValue *pv = (KlrValue *)param;
        if (!fn->opaque) {
            /*
             * The body was analyzed: the verdict is the fixed point of the graph.
             * A parameter with no node was only ever read, so it does not escape;
             * whether a caller in this module edges it must not change the answer.
             */
            param->escape = verdict(ctx, pv);
        } else if (param->noescape) {
            /* an opaque '@noesc' parameter is only read by the impl */
            param->escape = KLR_ESC_NONE;
        }
        /*
         * Otherwise keep the type-based default from klr_func_add_param: a scalar
         * parameter is NONE, an opaque reference parameter stays conservatively GLOBAL.
         */
    }

    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!is_alloc_insn(insn)) continue;
            insn->escape = verdict(ctx, (KlrValue *)insn);
        }
    }
}

static char *esc_name(int kind)
{
    switch (kind) {
        case KLR_ESC_NONE:
            return "no-escape";
        default:
            return "escapes";
    }
}

static void dump_func(EscCtx *ctx, KlrFunc *fn)
{
    (void)ctx;
    update_tags(fn);

    if (fn->klass) {
        fprintf(stdout, "\n--- Escape Analysis [@%s:%s] ---\n", fn->klass->name, fn->name);
    } else {
        fprintf(stdout, "\n--- Escape Analysis [@%s] ---\n", fn->name);
    }

    KlrParam *param;
    vector_foreach(param, &fn->params) {
        fprintf(stdout, "  param %s : %s\n", klr_value_name((KlrValue *)param),
                esc_name(param->escape));
    }

    KlrBasicBlock *bb;
    basic_block_foreach(bb, fn) {
        KlrInsn *insn;
        insn_foreach(insn, bb) {
            if (!is_alloc_insn(insn)) continue;
            fprintf(stdout, "  alloc %s (%s) : %s\n", klr_value_name((KlrValue *)insn),
                    insn->code == OP_NEW ? "new" : "build_tuple", esc_name(insn->escape));
        }
    }
}

static void foreach_func(KlrModule *m, void (*visit)(EscCtx *, KlrFunc *), EscCtx *ctx)
{
    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        visit(ctx, fn);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        func_foreach(fn, kls) {
            visit(ctx, fn);
        }
    }
}

void kl_escape_pass(KlrModule *m)
{
    if (!m || m->errors > 0) return;

    if (!escape_enabled()) return;

    /* the debugger reads the objects of the frame, so they have to stay on the heap */
    if (debug_info_enabled()) return;

    EscCtx ctx;
    hashmap_init(&ctx.nodes, _node_equal_);
    ctx.edges = NULL;
    ctx.nedges = 0;
    ctx.capacity = 0;
    vector_init_ptr(&ctx.queue);

    KlrFunc *fn;
    func_foreach(fn, m) {
        if (!fn) continue;
        analyze_func(&ctx, m, fn);
    }

    KlrKlass *kls;
    vector_foreach(kls, &m->klasses) {
        ASSERT(kls);
        func_foreach(fn, kls) {
            analyze_func(&ctx, m, fn);
        }
    }

    propagate(&ctx);

    foreach_func(m, record_func, &ctx);

    if (dump_escape_enabled()) {
        foreach_func(m, dump_func, &ctx);
        fflush(stdout);
    }

    free(ctx.edges);
    vector_fini(&ctx.queue);
    hashmap_fini(&ctx.nodes, _free_node_, NULL);
}

#ifdef __cplusplus
}
#endif
