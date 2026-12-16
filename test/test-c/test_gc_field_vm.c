/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Real-path field write barrier integration (CMS v1 step 5, docs/koala_gc_cms_v1.md
 * §4.4 L1/L2): the production OP_SET_FIELD (interpreter) and the compiled
 * kl_jit_set_field call (real JIT machine code) run under simulated CMS phases,
 * and their barrier records are inspected in the P-local WBBuffer. Complements
 * test_gc_field_wb.c (gc_wb_store called directly) and
 * test/test-run/test_jit_set_field.kl (real execution, GC_FULL only).
 *
 * Build: a mini koala. eval.c and jit/*.c live in the koala binary, so they are
 * compiled into the test; gc.c is white-box included for gc_switch and the
 * WBQueue (the test_gc_field_wb.c precedent). libkoala.so supplies the object
 * runtime (typeobj, modobj, funcobj, excobj, ...). The executable's gc and
 * scheduler-accessor symbols PREEMPT libkoala's copies (ELF global scope,
 * --export-dynamic, the same mechanism as the koala binary's -rdynamic), so
 * every allocation and barrier record -- including those from libkoala code --
 * lands in this test's single white-box heap. test_single_heap proves it.
 *
 * Phase simulation boundary (docs §5.1.5): one mutator, the GC thread never
 * collects during a simulated phase; allocation and JIT compilation happen in
 * GC_DONE only (gc_alloc_block asserts it). No production phase hook exists.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "atom.h"
#include "co/co.h"
#include "jit/jit.h"
#include "modobj.h"
#include "opcode_only.h"
#include "safepoint.h"
#include "testhelp.h"

/* white-box: gc_switch, gc_phase_valid, gc.wbq, gc_ref_obj, the gc heap */
#include "../../src/runtime/gc.c"

/* the JIT's fixed displacement (emit_get_field / emit_set_field): OBJECT_HEAD
 * is 16 bytes and a TValue is 16 bytes, so fields[off] sits at 16 + off*16 */
_Static_assert(offsetof(InstObject, fields) == 16, "InstObject.fields moved");
_Static_assert(sizeof(TValue) == 16, "TValue size changed");

/* ---- minimal M/P accessors, the test_proc.c precedent (no scheduler) ---- */

#define MAX_PROCS 8
static Processor procs[MAX_PROCS];
static _Thread_local ThreadState tls;
static _Thread_local ThreadState *cur_ts;

ThreadState *kl_m_current(void) { return cur_ts; }

/* vm.c is not linked: the setter co_m.c calls, the test_proc.c precedent */
void kl_m_set_current(ThreadState *ts) { cur_ts = ts; }

static int nmutators; /* 0 until the init_threads equivalent in setup */

int kl_p_count(void) { return nmutators; }

Processor *kl_p_at(int id) { return &procs[id]; }

static List all_g;

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &all_g) mark(ks);
}

/* ---- the VM state: a rooted G with a small static stack ---- */

#define NR_SLOTS 32
#define NR_ROOTS 3
static TValue stack[NR_SLOTS];

static void root_mark(Object *self) { gc_mark_stack((KoalaState *)self); }

/* task_type of vm.c, reduced to what this test needs (the test_proc.c
 * precedent): a G keeps its VM stack alive. libkoala references it. */
TypeObject task_type = {
    .name = "Task",
    .objsize = sizeof(KoalaState),
    ._mark = root_mark,
};

static KoalaState *ks;

/* ---- the module, the bytecode, the class ---- */

/* setf(obj, val): obj.fields[0] = val; return val. malloc'd: module_free_hook
 * frees m->codes */
static uint32_t *insns;

static Object *m;
static CodeObject *co;
static TypeObject *cell_tp;
static Object *inst, *a, *b;

static void setup(void)
{
    /* production order (vm.c koala_initialize / kl_run_first_g): gc_init
     * runs before init_threads, while kl_p_count() is still 0; gc_ready
     * runs after every mutator is started and preallocates the WB buffers */
    gc_init();
    init_atom();
    kl_init_module_stbl();

    nmutators = 1; /* the init_threads equivalent */
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    init_list(&all_g);

    ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &task_type, 0);
    ks->stack_base = stack;
    ks->stack_top = stack + NR_ROOTS;
    ks->stack_limit = stack + NR_SLOTS;
    ks->stack_size = NR_SLOTS;
    ks->c_stack_limit = (char *)16;
    list_push_back(&all_g, &ks->task.all_link);
    tls.p = &procs[0];
    tls.current = ks;
    kl_m_set_current(&tls);

    /* FORMAT_RRImm: rd=0 (obj), rs=1 (val), off=0; FORMAT_Rx: ret r1 */
    insns = malloc(2 * sizeof(uint32_t));
    insns[0] = (OP_SET_FIELD << 24) | (0 << 16) | (1 << 8) | 0;
    insns[1] = (OP_RET << 24) | 1;

    m = kl_new_module("gc_field_vm");
    kl_mo_set_code(m, insns, 2);
    co = (CodeObject *)kl_new_code("setf", m);
    co->cs.nlocals = 2;
    co->cs.nargs = 2;
    co->cs.max_call_args = 0;
    co->cs.start_pc = 0;
    co->cs.num_insns = 2;
    co->cs.filename = "test_gc_field_vm.c";
    kl_mo_add_func(m, "setf", (Object *)co);
    ((ModuleObject *)m)->num_funcs = 1;

    cell_tp = kl_new_type("Cell", TP_FLAGS_CLASS);
    kl_tp_add_field(cell_tp, "v", kl_new_field("v", 0, 0, (Object *)cell_tp));
    kl_mo_add_type(m, cell_tp);

    /* the standard allocation path: no _alloc, objsize 0 (docs §4.1) */
    inst = kl_new_instance(cell_tp);
    a = kl_new_instance(cell_tp);
    b = kl_new_instance(cell_tp);
    stack[0] = obj_value(inst);
    stack[1] = obj_value(a);
    stack[2] = obj_value(b);

    gc_ready();
}

/* ---- helpers ---- */

static WBBuffer *wb(void) { return kl_p_at(0)->wb; }

static InstObject *I(void) { return (InstObject *)inst; }

/* the production call path: kl_call_code dispatches interpreter vs native */
static TValue call_setf(TValue val)
{
    TValue args[2] = { obj_value(inst), val };
    return kl_call_code((Object *)co, args, 2);
}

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

/* libkoala's allocations must land in the white-box heap (symbol preemption) */
static void test_single_heap(void)
{
    test_cond("vm wb: kl_new_instance uses the standard layout",
              cell_tp->_alloc == NULL && cell_tp->objsize == 0 && NR_FIELDS(I()) == 1);
    /* gc_init ran with kl_p_count()==0 (production order): gc_ready must
     * have preallocated a buffer for every registered P */
    test_cond("vm wb: every P owns a buffer after gc_ready", wb() != NULL);
    test_cond("vm wb: libkoala allocation lands in the white-box heap",
              gc_ref_obj(&stack[0]) == inst);
    gc_collect();
    GCStats s;
    gc_get_stats(&s);
    test_cond("vm wb: rooted instances survive a FULL collect", s.last.freed == 0);
}

/* GC_FULL: the interpreter stores without records. Runs before any JIT
 * compilation: kl_call_code prefers co->jit whenever an entry exists. */
static void test_barrier_off(void)
{
    /* force the interpreter: jit_tried with no entry skips compilation */
    co->jit_tried = 1;
    gc_wb_reset(wb());
    TValue r = call_setf(obj_value(a));
    test_cond("vm wb: interpreter stores in GC_FULL, no record",
              r.obj == a && I()->fields[0].obj == a && wb()->count == 0);
}

/* CO_MARK: the interpreter records the new reference. Still no JIT entry:
 * a compiled co->jit would silently take over every call_setf below. */
static void test_interp_on(void)
{
    ASSERT(co->jit == NULL);
    enter_comark();
    gc_wb_reset(wb());
    call_setf(obj_value(a));
    test_cond("vm wb: interpreter records the new reference",
              wb()->count == 1 && wb()->entries[0] == a && I()->fields[0].obj == a);

    gc_wb_reset(wb());
    call_setf(int64_value(42));
    test_cond("vm wb: interpreter value store records nothing",
              wb()->count == 0 && I()->fields[0].ival == 42);

    gc_wb_reset(wb());
    call_setf(obj_value(a));
    call_setf(obj_value(b));
    test_cond("vm wb: interpreter overwrite records both references",
              wb()->count == 2 && wb()->entries[0] == a && wb()->entries[1] == b &&
              I()->fields[0].obj == b);
    exit_comark();
}

/* CO_MARK: the JIT helper records exactly like the interpreter */
static void test_jit_on(void)
{
    /* real JIT: compile once in GC_DONE (gc_alloc_block asserts the phase),
     * then the production native dispatch. Both args are references, so
     * jit_params_ok accepts them and kl_call_code runs co->jit->fn. */
    co->jit = kl_jit_compile(co);
    test_cond("vm wb: JIT compiled setf", co->jit != NULL && co->jit->fn != NULL);
    gc_wb_reset(wb());
    TValue r = call_setf(obj_value(b));
    test_cond("vm wb: JIT stores in GC_FULL, no record",
              r.obj == b && I()->fields[0].obj == b && wb()->count == 0);

    enter_comark();
    gc_wb_reset(wb());
    call_setf(obj_value(a));
    test_cond("vm wb: JIT records the new reference",
              wb()->count == 1 && wb()->entries[0] == a && I()->fields[0].obj == a);

    gc_wb_reset(wb());
    call_setf(int64_value(7));
    test_cond("vm wb: JIT value store records nothing",
              wb()->count == 0 && I()->fields[0].ival == 7);

    gc_wb_reset(wb());
    call_setf(obj_value(a));
    call_setf(obj_value(b));
    test_cond("vm wb: JIT overwrite records both references",
              wb()->count == 2 && wb()->entries[0] == a && wb()->entries[1] == b &&
              I()->fields[0].obj == b);

    /* direct native entry: the machine code itself, linked as kl_call_code does */
    gc_wb_reset(wb());
    CallFrame cf;
    memset(&cf, 0, sizeof(cf));
    cf.code = co;
    cf.module = m;
    cf.nlocals = 2;
    cf.ks = ks;
    cf.locals = ks->stack_top;
    cf.locals[0] = obj_value(inst);
    cf.locals[1] = obj_value(a);
    ks->cf = &cf;
    TValue out;
    co->jit->fn(cf.locals, &out, ks);
    ks->cf = NULL;
    test_cond("vm wb: direct native entry records the new reference",
              out.obj == a && wb()->count == 1 && wb()->entries[0] == a &&
              I()->fields[0].obj == a);
    exit_comark();
}

/* CO_MARK: JIT field stores fill a buffer and submit it, like any producer */
static void test_rotation(void)
{
    enter_comark();
    gc_wb_reset(wb());
    for (int i = 0; i < GC_WB_CAP; i++) call_setf(obj_value(a));
    test_cond("vm wb: JIT stores fill the buffer",
              wb()->count == GC_WB_CAP && gc.wbq.filled_head == NULL);
    call_setf(obj_value(b));
    test_cond("vm wb: JIT overflow submits and switches",
              wb()->count == 1 && wb()->entries[0] == b && gc.wbq.filled_head != NULL);
    WBBuffer *f = gc_wb_take_filled(&gc.wbq);
    test_cond("vm wb: submitted buffer holds every JIT record",
              f != NULL && f->count == GC_WB_CAP && f->entries[0] == a &&
              f->entries[GC_WB_CAP - 1] == a);
    if (f != NULL) gc_wb_return(&gc.wbq, f);
    gc_wb_reset(wb());
    exit_comark();
}

/* the same compiled code across off -> on -> off, twice */
static void test_phase_cycles(void)
{
    gc_wb_reset(wb());
    call_setf(obj_value(b));
    test_cond("vm wb: off again after the cycle", wb()->count == 0);

    enter_comark();
    call_setf(obj_value(a));
    test_cond("vm wb: second cycle records again with the same code",
              wb()->count == 1 && wb()->entries[0] == a);
    exit_comark();
    gc_wb_reset(wb());
    call_setf(obj_value(b));
    test_cond("vm wb: off after the second cycle", wb()->count == 0);
}

/* a FULL collect after the cycles: the field keeps its target alive */
static void test_field_root(void)
{
    call_setf(obj_value(b));
    stack[2] = nil_value; /* b reachable only through inst.fields[0] */
    gc_collect();
    GCStats s;
    gc_get_stats(&s);
    test_cond("vm wb: field-only target survives a FULL collect",
              s.last.freed == 0 && I()->fields[0].obj == b);

    call_setf(nil_value);
    gc_collect();
    gc_get_stats(&s);
    test_cond("vm wb: dropped field target is collected", s.last.freed == 1);
}

static void teardown(void)
{
    /* CallFrames are malloc'd and cached on ks (co_g.c release_exec frees
     * them for real Gs); this mini-koala must drain both lists itself */
    CallFrame *cf = ks->cf;
    while (cf) {
        CallFrame *back = cf->back;
        free(cf);
        cf = back;
    }
    ks->cf = NULL;
    cf = ks->cf_cache;
    while (cf) {
        CallFrame *back = cf->back;
        free(cf);
        cf = back;
    }
    ks->cf_cache = NULL;

    memset(stack, 0, sizeof(stack));
    /* the koala_finalize order: static types, then the heap, then the tables */
    kl_fini_static_types();
    gc_fini();
    kl_fini_module_stbl();
    fini_atom();
}

int main(void)
{
    setup();
    test_single_heap();
    test_barrier_off();
    test_interp_on();
    test_jit_on();
    test_rotation();
    test_phase_cycles();
    test_field_root();
    teardown();
    test_cond("vm wb: heap fully freed", gc_used() == 0);
    test_report();
    if (__failed_tests) return 1;
    return 0;
}
