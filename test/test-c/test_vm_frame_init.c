/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * VM call frame initialization (issue 164): a new frame's non-argument locals
 * and its outgoing call area must be nil before the frame is first visible to
 * the GC (the function-entry safepoint). Stale references left there by an
 * earlier, deeper call would otherwise be scanned as roots by gc_mark_stack.
 *
 * Deterministic: the stack is prefilled with non-nil sentinels, then
 * kl_call_code builds a frame with nlocals > nargs. The callee returns a
 * non-argument local, which must be nil; the out-arg area must be nil too.
 * No GC timing is involved. Build: the test_gc_field_vm.c mini koala.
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

/* white-box: gc heap and gc_mark_stack */
#include "../../src/runtime/gc.c"

#define MAX_PROCS 8
static Processor procs[MAX_PROCS];
static _Thread_local ThreadState tls;
static _Thread_local ThreadState *cur_ts;

ThreadState *kl_m_current(void) { return cur_ts; }

void kl_m_set_current(ThreadState *ts) { cur_ts = ts; }

static int nmutators;

int kl_p_count(void) { return nmutators; }

Processor *kl_p_at(int id) { return &procs[id]; }

static List all_g;

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &all_g) mark(ks);
}

#define NR_SLOTS 32
#define NR_ROOTS 1
#define SENTINEL 0x5a5a
static TValue stack[NR_SLOTS];

static void root_mark(Object *self) { gc_mark_stack((KoalaState *)self); }

TypeObject task_type = {
    .name = "Task",
    .objsize = sizeof(KoalaState),
    ._mark = root_mark,
};

static KoalaState *ks;
static Object *m;
static CodeObject *co;

/* f(a): nlocals 3, nargs 1, max_call_args 2; body: ret r2 */
#define F_NLOCALS 3
#define F_NARGS   1
#define F_MAXCALL 2

static void setup(void)
{
    gc_init();
    init_atom();
    kl_init_module_stbl();

    nmutators = 1;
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

    /* pc 0: f: ret r2 */
    uint32_t *insns = malloc(1 * sizeof(uint32_t));
    insns[0] = (OP_RET << 24) | 2;

    m = kl_new_module("vm_frame_init");
    kl_mo_set_code(m, insns, 1);
    co = (CodeObject *)kl_new_code("f", m);
    co->cs.nlocals = F_NLOCALS;
    co->cs.nargs = F_NARGS;
    co->cs.max_call_args = F_MAXCALL;
    co->cs.start_pc = 0;
    co->cs.num_insns = 1;
    co->cs.filename = "test_vm_frame_init.c";
    kl_mo_add_func(m, "f", (Object *)co);
    /* force the interpreter: the C path is under test */
    co->jit_tried = 1;
    ((ModuleObject *)m)->num_funcs = 1;

    gc_ready();
}

/* every slot above the roots holds a non-nil stale value */
static void prefill(void)
{
    for (int i = NR_ROOTS; i < NR_SLOTS; i++) stack[i] = int64_value(SENTINEL);
}

static void test_call_code_clears_frame(void)
{
    prefill();
    TValue args[1] = { int64_value(7) };
    TValue *base = ks->stack_top;
    TValue r = kl_call_code((Object *)co, args, F_NARGS);

    test_cond("frame init: non-argument local is nil at entry", is_nil(&r));
    test_cond("frame init: argument copied", base[0].tag == TAG_INT64 && base[0].ival == 7);

    int area_nil = 1;
    for (int i = F_NARGS; i < F_NLOCALS + F_MAXCALL; i++) {
        if (!is_nil(&base[i])) area_nil = 0;
    }
    test_cond("frame init: locals and out-arg area are nil", area_nil);
    test_cond("frame init: slot above the scan range untouched",
              base[F_NLOCALS + F_MAXCALL].ival == SENTINEL);
    test_cond("frame init: stack_top restored", ks->stack_top == base);
}

int main(void)
{
    setup();
    test_call_code_clears_frame();
    test_report();
}
