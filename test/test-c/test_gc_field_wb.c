/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Class instance field write barrier (CMS v1 step 5, docs/koala_gc_cms_v1.md
 * §4.4): L1/L2 record-level tests on the standard InstObject layout. The test
 * white-box includes gc.c (the gcverify.c precedent) to drive gc_switch and
 * inspect the P-local WBBuffer and the filled queue directly; production
 * carries no phase hook. The stores below are the exact production call both
 * OP_SET_FIELD and kl_jit_set_field perform (gc_wb_store on fields[off]);
 * real interpreter/JIT execution semantics run in GC_FULL (barrier off) in
 * test/test-run/test_jit_set_field.kl.
 *
 * Phase simulation boundary (docs §5.1.5): the test thread is the only
 * mutator and the GC thread never collects during a simulated CMS phase, so
 * the world is effectively stopped; gc_collect and every allocation run only
 * in GC_DONE (gc_alloc_block asserts it; real CMS allocation is step 10B).
 */

#include <stdint.h>
#include <string.h>
#include "co/co.h"
#include "safepoint.h"
#include "testhelp.h"

/* white-box: gc_switch, gc_phase_valid, gc.wbq, gc_ref_obj, the gc heap */
#include "../../src/runtime/gc.c"

/* Node: a reference target, freed nodes are counted */
typedef struct _Node {
    OBJECT_HEAD
    Object *left;
    Object *right;
} Node;

static int nr_freed;

static void node_mark(Object *self)
{
    Node *n = (Node *)self;
    gc_mark(n->left);
    gc_mark(n->right);
}

static void node_free(Object *self)
{
    (void)self;
    nr_freed++;
}

/* gc.c references type_type; typeobj.c is not linked into this test */
TypeObject type_type;

static TypeObject node_type = {
    .name = "Node",
    ._free = node_free,
    ._mark = node_mark,
};

/* the standard instance layout: OBJECT_HEAD then inline TValue fields[],
 * scanned exactly like typeobj.c's instance _mark */
static void inst_mark(Object *self)
{
    InstObject *inst = (InstObject *)self;
    for (size_t i = 0; i < NR_FIELDS(inst); i++) gc_mark_value(&inst->fields[i]);
}

static TypeObject inst_type = {
    .name = "Inst",
    ._mark = inst_mark,
};

/* interface tables for the reference-identification checks */
static TypeObject wb_val_type = { .name = "WbVal", .flags = TP_FLAGS_VALUE };
static IntfTable wb_ref_itab = { .tp = &node_type };
static IntfTable wb_val_itab = { .tp = &wb_val_type };

#define NR_SLOTS 8
static TValue stack[NR_SLOTS];

static void root_mark(Object *self) { gc_mark_stack((KoalaState *)self); }

static TypeObject root_type = {
    .name = "Task",
    ._mark = root_mark,
};

#define MAX_PROCS 8
static Processor procs[MAX_PROCS];
static _Thread_local int proc_id;
static _Thread_local ThreadState tls;

ThreadState *kl_m_current(void)
{
    tls.p = &procs[proc_id];
    return &tls;
}

static int nmutators = 1;

int kl_p_count(void) { return nmutators; }

Processor *kl_p_at(int id) { return &procs[id]; }

static List all_g;

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &all_g) mark(ks);
}

static void init_root(void)
{
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    init_list(&all_g);
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &root_type, 0);
    ks->stack_base = stack;
    ks->stack_top = stack + NR_SLOTS;
    list_push_back(&all_g, &ks->task.all_link);
    tls.current = ks;
}

static void clear_roots(void) { memset(stack, 0, sizeof(stack)); }

static void collect(void)
{
    nr_freed = 0;
    gc_collect();
}

static Node *new_node(void)
{
    Node *n = gc_alloc(sizeof(Node));
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

static Node *new_perm_node(void)
{
    Node *n = gc_alloc_perm(sizeof(Node), 0);
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

static InstObject *new_inst(size_t nfields)
{
    InstObject *inst = gc_alloc(sizeof(InstObject) + nfields * sizeof(TValue));
    INIT_OBJECT_HEAD(inst, &inst_type, nfields);
    for (size_t i = 0; i < nfields; i++) inst->fields[i] = nil_value;
    return inst;
}

/* the exact store both OP_SET_FIELD (vm_ops.h) and kl_jit_set_field (eval.c)
 * perform: gc_wb_store on the inline field slot */
static void set_field(InstObject *inst, int off, TValue val)
{
    gc_wb_store(&inst->fields[off], val);
}

static WBBuffer *wb(void) { return procs[0].wb; }

/* the sole mutator resets its own partial buffer between checks; no GC
 * thread is consuming during the simulation (world effectively stopped) */
static void wb_reset(void) { gc_wb_reset(wb()); }

static void enter_comark(void)
{
    gc_switch(GC_MARK_ROOTS);
    gc_switch(GC_CO_MARK);
}

static void exit_comark(void)
{
    gc_switch(GC_REMARK);
    gc_switch(GC_SWEEP);
    gc_switch(GC_DONE);
}

static InstObject *inst;
static Node *a, *b, *c;

/* barrier off in GC_DONE and across a FULL cycle: plain stores, zero records */
static void test_off(void)
{
    clear_roots();
    inst = new_inst(2);
    a = new_node();
    stack[0] = obj_value(inst);
    stack[1] = obj_value(a);

    set_field(inst, 0, obj_value(a));
    test_cond("field wb: off in GC_DONE, store works, zero records",
              inst->fields[0].obj == (Object *)a && wb()->count == 0 &&
              gc.wbq.filled_head == NULL);

    collect();
    set_field(inst, 0, obj_value(a));
    test_cond("field wb: still off after a FULL cycle",
              inst->fields[0].obj == (Object *)a && wb()->count == 0 &&
              gc.wbq.filled_head == NULL);
}

/* barrier on in CO_MARK: records the NEW reference target, filters the rest.
 * Allocation asserts GC_DONE (real CMS allocation is step 10B), so every
 * object is allocated up front; only stores run inside the simulated phase. */
static void test_on(void)
{
    b = new_node();
    c = new_node();
    stack[2] = obj_value(b);
    stack[3] = obj_value(c);
    Node *pm = new_perm_node();
    Object *meta = gc_alloc(sizeof(Object));
    INIT_OBJECT_HEAD(meta, &type_type, 0);

    enter_comark();
    set_field(inst, 0, obj_value(b)); /* record b, not inst, not old a */
    set_field(inst, 1, int64_value(42));
    set_field(inst, 1, nil_value);
    set_field(inst, 1, obj_value(pm)); /* perm: never collected, no record */
    set_field(inst, 1, obj_value(meta)); /* type object: no record */
    set_field(inst, 1, intf_value(&wb_ref_itab, b)); /* unwrapped: record b */
    set_field(inst, 1, intf_value(&wb_val_itab, (Object *)42)); /* value: none */
    test_cond("field wb: on in CO_MARK, only new reference targets recorded",
              wb()->count == 2 && wb()->entries[0] == b && wb()->entries[1] == b);

    set_field(inst, 0, obj_value(c)); /* overwrite records the newest target */
    test_cond("field wb: overwrite records the newest target only",
              wb()->count == 3 && wb()->entries[2] == c &&
              inst->fields[0].obj == (Object *)c);
    wb_reset();
}

/* a full buffer is submitted on the next append, never overwritten */
static void test_rotation(void)
{
    for (int i = 0; i < GC_WB_CAP; i++) set_field(inst, 0, obj_value(a));
    test_cond("field wb: full buffer not yet submitted",
              wb()->count == GC_WB_CAP && gc.wbq.filled_head == NULL);

    set_field(inst, 0, obj_value(b));
    test_cond("field wb: overflow submits the old buffer and switches",
              wb()->count == 1 && wb()->entries[0] == b &&
              gc.wbq.filled_head != NULL);

    WBBuffer *f = gc_wb_take_filled(&gc.wbq);
    test_cond("field wb: submitted buffer holds every record",
              f != NULL && f->count == GC_WB_CAP && f->entries[0] == a &&
              f->entries[GC_WB_CAP - 1] == a);
    /* test_cond only accumulates failures: never return a NULL buffer */
    if (f != NULL) gc_wb_return(&gc.wbq, f);
    test_cond("field wb: queue empty after drain", gc.wbq.filled_head == NULL);
    wb_reset();
}

/* leaving CO_MARK turns the barrier off; field-only targets survive FULL */
static void test_phase_cycle(void)
{
    gc_switch(GC_REMARK);
    set_field(inst, 0, obj_value(b));
    test_cond("field wb: off again in REMARK", wb()->count == 0);
    gc_switch(GC_SWEEP);
    gc_switch(GC_DONE);

    /* b reachable only through inst.fields[0]; c unreachable */
    stack[2] = nil_value;
    stack[3] = nil_value;
    collect();
    test_cond("field wb: field-only target survives, garbage freed",
              nr_freed == 1 && inst->fields[0].obj == (Object *)b);

    set_field(inst, 0, nil_value);
    collect();
    test_cond("field wb: dropped field target freed", nr_freed == 1);

    /* a second simulated CMS cycle records again (cross-cycle switch) */
    enter_comark();
    set_field(inst, 0, obj_value(a));
    test_cond("field wb: records again in the next CMS cycle",
              wb()->count == 1 && wb()->entries[0] == a);
    wb_reset();
    exit_comark();
    collect();
    test_cond("field wb: FULL collect works after the second cycle",
              gc_phase() == GC_DONE);
}

static void test_phase_edges(void)
{
    test_cond("phase: legal CMS edges",
              gc_phase_valid(GC_DONE, GC_MARK_ROOTS) &&
              gc_phase_valid(GC_MARK_ROOTS, GC_CO_MARK) &&
              gc_phase_valid(GC_CO_MARK, GC_REMARK) &&
              gc_phase_valid(GC_REMARK, GC_SWEEP) &&
              gc_phase_valid(GC_SWEEP, GC_DONE));
    test_cond("phase: illegal edges rejected",
              !gc_phase_valid(GC_DONE, GC_CO_MARK) &&
              !gc_phase_valid(GC_CO_MARK, GC_DONE) &&
              !gc_phase_valid(GC_FULL, GC_MARK_ROOTS) &&
              !gc_phase_valid(GC_REMARK, GC_CO_MARK));
}

static void test_fini(void)
{
    clear_roots();
    gc_fini();
    test_cond("fini: no memory left", gc_used() == 0);
}

int main(void)
{
    gc_init();
    init_root();
    gc_ready();
    test_off();
    test_on();
    test_rotation();
    test_phase_cycle();
    test_phase_edges();
    test_fini();
    test_report();
    return 0;
}
