/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * CMS simulated mark closure + VERIFY (steps 8.2-8.8: Initial Mark, WBBuffer
 * consumption, concurrent mark, Remark, G/Task lifecycle, force_full full-STW
 * fallback, L3 closure + independent STW VERIFY; docs/koala_gc_cms_v1.md §3.3,
 * §2.3, §3.1, §5.1). The test white-box includes gcverify.c (which includes
 * gc.c with the MARK/VERIFY split) to drive gc_initial_mark / gc_consume_filled
 * / gc_consume_local_wbs / gc_remark / gc_abandon_mark / gc_reset_mark_colors
 * / gc_switch, inspect colors and the gray queue directly, AND reuse the
 * independent STW VERIFY on each completed closure; production carries no test
 * hook.
 *
 * Phase simulation boundary (docs §5.1.5): the test thread is the only
 * mutator and the GC thread never collects during a simulated CMS phase, so
 * the world is effectively stopped; every allocation runs in GC_DONE
 * (gc_alloc_block asserts it; real CMS allocation is step 10B).
 *
 * Checks: roots and every alive G's Task fields / VM stack / CallFrame /
 * ShadowStack are scanned inside STW-1; the G itself stays GRAY (Remark
 * re-expands it); BYTES blacken immediately; indirect references stay WHITE
 * (no recursive gray expansion); shared objects enqueue exactly once. VERIFY
 * re-walks the closure read-only (no color / queue / phase / stat change) and
 * allows floating garbage; the L3 graph spans ordinary / VALUES / BYTES /
 * unknown-type blocks, a cycle, a shared block and a barrier-deferred target.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "co/co.h"
#include "safepoint.h"
#include "testhelp.h"

/* white-box: gc_initial_mark, gc_switch, gc.gray_dq, the gc heap */
/* gcverify.c white-box includes gc.c (renaming its gc_mark to gc_mark_prod)
 * and interposes the MARK/VERIFY split, so this test reuses the independent
 * STW VERIFY (step 8.8) without duplicating gc.c or the verifier. */
#include "gcverify.c"

/* ---- minimal harness, mirrored from test_gc_field_wb.c ---- */

typedef struct _Node {
    OBJECT_HEAD
    Object *left;
    Object *right;
} Node;

static int nr_freed;

/* per-object free tracking (step 8.6): record frees by pointer so the test
 * never reads a collected slot's header */
#define LC_WATCH_MAX 16
static Object *lc_watch[LC_WATCH_MAX];
static int lc_freed[LC_WATCH_MAX];
static int lc_watch_n;
static void lc_watch_reset(void) { lc_watch_n = 0; }
static void lc_watch_add(Object *o)
{
    ASSERT(lc_watch_n < LC_WATCH_MAX);
    lc_watch[lc_watch_n] = o;
    lc_freed[lc_watch_n] = 0;
    lc_watch_n++;
}
static int lc_was_freed(Object *o)
{
    for (int i = 0; i < lc_watch_n; i++) {
        if (lc_watch[i] == o) return lc_freed[i];
    }
    return -1;
}

/* GC-level free hook: fires for EVERY collected block (Node and G alike),
 * before the slot is poisoned, so the lifecycle test can track frees by
 * pointer without reading a collected header. */
static void lc_on_free(void *ptr, int kind, size_t size)
{
    (void)kind;
    (void)size;
    for (int i = 0; i < lc_watch_n; i++) {
        if (lc_watch[i] == ptr) lc_freed[i] = 1;
    }
}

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

/* a perm root block traced by _mark on every collection */
typedef struct _RootBox {
    OBJECT_HEAD
    Object *child;
} RootBox;

static void rootbox_mark(Object *self) { gc_mark(((RootBox *)self)->child); }

static TypeObject rootbox_type = {
    .name = "RootBox",
    ._mark = rootbox_mark,
};

/* holds a raw GC block pointer (e.g. a BYTES array, not an Object) */
typedef struct _Holder {
    OBJECT_HEAD
    void *block;
} Holder;

static void holder_mark(Object *self) { gc_mark(((Holder *)self)->block); }

static TypeObject holder_type = {
    .name = "Holder",
    ._mark = holder_mark,
};

/* the G type: mirrors kl_g_mark (vm.c), the production task_type._mark */
static int g_scans; /* counts G _mark invocations: proves Remark force re-scan */
static void g_mark(Object *self)
{
    KoalaState *ks = (KoalaState *)self;
    TaskStruct *t = &ks->task;
    if (gc_verify_active()) {
        /* VERIFY: route every reference through the split (read-only) and
         * mirror the stack scan — gc_mark_value/gc_mark_stack would call
         * gc_mark_prod and mutate colors/queues. g_scans is not counted. */
        gc_mark(t->fn);
        for (int i = 0; i < t->nargs; i++) {
            Object *o = gc_ref_obj(&t->args[i]);
            if (o) gc_mark(o);
        }
        Object *r = gc_ref_obj(&t->result);
        if (r) gc_mark(r);
        gc_mark(t->group);
        if (ks->stack_base) gc_verify_scan_stack(ks);
        return;
    }
    g_scans++;
    gc_mark(t->fn);
    for (int i = 0; i < t->nargs; i++) gc_mark_value(&t->args[i]);
    gc_mark_value(&t->result);
    gc_mark(t->group);
    if (ks->stack_base) gc_mark_stack(ks);
}

static TypeObject g_type = {
    .name = "Task",
    ._mark = g_mark,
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

static Node *new_node(void)
{
    Node *n = gc_alloc(sizeof(Node));
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

static KoalaState *new_g(TValue *stack_base, int nslots)
{
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    memset(ks, 0, sizeof(*ks));
    INIT_OBJECT_HEAD(ks, &g_type, 0);
    ks->stack_base = stack_base;
    ks->stack_top = stack_base + nslots;
    list_push_back(&all_g, &ks->task.all_link);
    return ks;
}

/* color inspection: white-box GCHeader, no test mirror needed */
static int color_of(void *p) { return GC_HEADER(p)->color; }

/* ---- the graph ---- */

static TValue stack1[2], stack2[2];
static KoalaState *ks1, *ks2;
static Node *fn, *arg, *result, *group, *shared, *slot, *module, *holder_node;
static Node *indirect1, *indirect2;
static Holder *hb;
static void *bytes;
static TValue *args;
static CallFrame cf1;
static Object *shadowed;
static void *ss_slots[1];
static ShadowStack ss;

static void build_graph(void)
{
    /* permanent roots: one pre-grays the G itself, one holds a BYTES block */
    RootBox *root1 = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(root1, &rootbox_type, 0);
    Holder *root2 = gc_alloc_perm(sizeof(Holder), 1);
    INIT_OBJECT_HEAD(root2, &holder_type, 0);

    fn = new_node();
    arg = new_node();
    result = new_node();
    group = new_node();
    shared = new_node();
    slot = new_node();
    module = new_node();
    holder_node = new_node();
    indirect1 = new_node();
    indirect2 = new_node();
    shared->left = (Object *)indirect1;
    fn->left = (Object *)indirect2;

    hb = gc_alloc(sizeof(Holder));
    INIT_OBJECT_HEAD(hb, &holder_type, 0);
    bytes = gc_alloc_bytes(16);
    hb->block = bytes;
    root2->block = bytes;

    /* G 1: every reference channel kl_g_mark covers */
    ks1 = new_g(stack1, 2);
    args = malloc(sizeof(TValue));
    args[0] = obj_value((Object *)arg);
    ks1->task.fn = (Object *)fn;
    ks1->task.args = args;
    ks1->task.nargs = 1;
    ks1->task.result = obj_value((Object *)result);
    ks1->task.group = (struct _GroupObject *)group;
    stack1[0] = obj_value((Object *)shared);
    stack1[1] = obj_value((Object *)slot);
    cf1.module = (Object *)module;
    ks1->cf = &cf1;
    shadowed = (Object *)holder_node;
    ss_slots[0] = &shadowed;
    ss.back = NULL;
    ss.count = 1;
    ss.slots = ss_slots;
    ks1->shadow = &ss;
    root1->child = (Object *)ks1;

    /* G 2: shares `shared` with G 1's stack (dedup), holds the Holder */
    ks2 = new_g(stack2, 2);
    stack2[0] = obj_value((Object *)shared);
    stack2[1] = obj_value((Object *)hb);

    tls.current = ks1;
}

/* One simulated CMS cycle starts like the production STW-1: fresh per-cycle
 * stats (gc_do_collect zeroes them), then return every P's spans first, like
 * gc_do_collect does: the real gc_sweep below must see every slot, and no
 * allocation may happen inside the simulated phases. */
static void begin_simulated_cycle(void)
{
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_flush_mcaches();
    gc_switch(GC_MARK_ROOTS);
    gc_initial_mark();
}

/* Run the independent STW VERIFY on a completed mark closure (gray_dq empty,
 * before Sweep) and prove it is side-effect free: phase, gray queue (empty and
 * unchanged), filled head/tail, every P-local buffer pointer + count,
 * force_full, the production scan stats and the G re-scan counter are all
 * unchanged. The verifier's own audit panics on any reachable white / gray
 * residue / dangling FREE reference, so a clean return is the closure check. */
static void verify_closure(const char *label)
{
    GCState phase = gc_phase();
    int64_t gray = wsdq_size(&gc.gray_dq);
    WBBuffer *filled_head = gc.wbq.filled_head;
    WBBuffer *filled_tail = gc.wbq.filled_tail;
    int ff = atomic_load_explicit(&gc.force_full, memory_order_acquire);
    size_t scanned = gc.stats.last.scanned;
    int scans = g_scans;
    int np = kl_p_count();
    WBBuffer *local_wb[MAX_PROCS];
    uint32_t local_cnt[MAX_PROCS];
    for (int i = 0; i < np; i++) {
        local_wb[i] = kl_p_at(i)->wb;
        local_cnt[i] = 0;
        if (local_wb[i]) local_cnt[i] = local_wb[i]->count;
    }
    GCVerifyStats st;
    gc_verify(&st);
    int locals_ok = 1;
    for (int i = 0; i < np; i++) {
        WBBuffer *b = kl_p_at(i)->wb;
        if (b != local_wb[i]) locals_ok = 0;
        uint32_t c = 0;
        if (b) c = b->count;
        if (c != local_cnt[i]) locals_ok = 0;
    }
    test_cond(label,
              gray == 0 && gc_phase() == phase && wsdq_size(&gc.gray_dq) == gray &&
              gc.wbq.filled_head == filled_head && gc.wbq.filled_tail == filled_tail &&
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == ff &&
              gc.stats.last.scanned == scanned && g_scans == scans && locals_ok);
}

/* STW-1: roots + G fields/stacks scanned, no recursive expansion */
static void test_initial_mark(void)
{
    begin_simulated_cycle();

    test_cond("initial mark: G itself stays gray",
              color_of(ks1) == GC_COLOR_GRAY && color_of(ks2) == GC_COLOR_GRAY);
    test_cond("initial mark: task fn/args/result/group gray",
              color_of(fn) == GC_COLOR_GRAY && color_of(arg) == GC_COLOR_GRAY &&
              color_of(result) == GC_COLOR_GRAY && color_of(group) == GC_COLOR_GRAY);
    test_cond("initial mark: vm stack and callframe module gray",
              color_of(shared) == GC_COLOR_GRAY && color_of(slot) == GC_COLOR_GRAY &&
              color_of(module) == GC_COLOR_GRAY);
    test_cond("initial mark: shadow stack referent gray",
              color_of(holder_node) == GC_COLOR_GRAY);
    test_cond("initial mark: bytes blackened immediately", color_of(bytes) == GC_COLOR_BLACK);
    test_cond("initial mark: holder gray, not expanded", color_of(hb) == GC_COLOR_GRAY);
    test_cond("initial mark: indirect references stay white",
              color_of(indirect1) == GC_COLOR_WHITE && color_of(indirect2) == GC_COLOR_WHITE);

    /* ks1..2, fn, arg, result, group, shared, slot, module, holder_node, hb;
     * ks1 (root + kl_p_mark) and shared (both G stacks) enqueue once */
    test_cond("initial mark: shared objects enqueue exactly once",
              wsdq_size(&gc.gray_dq) == 11);
}

/* Remark drain: gc_scan expands the deferred gray objects to a fixpoint */
static void test_remark_drain(void)
{
    gc_switch(GC_CO_MARK);
    gc_switch(GC_REMARK);
    gc_scan();

    test_cond("remark drain: gray queue empty", wsdq_size(&gc.gray_dq) == 0);
    test_cond("remark drain: indirect references reached",
              color_of(indirect1) == GC_COLOR_BLACK && color_of(indirect2) == GC_COLOR_BLACK);
    test_cond("remark drain: G and holder black",
              color_of(ks1) == GC_COLOR_BLACK && color_of(ks2) == GC_COLOR_BLACK &&
              color_of(hb) == GC_COLOR_BLACK && color_of(bytes) == GC_COLOR_BLACK);
    verify_closure("remark drain: VERIFY closure clean, no side effects");
}

/* finish the simulated cycle with a REAL sweep, then prove FULL starts from
 * a clean white world: stale BLACK would make gc_mark skip live subtrees */
static void test_full_after(void)
{
    gc_switch(GC_SWEEP);
    gc_sweep();
    test_cond("simulated sweep: colors reset to white",
              color_of(shared) == GC_COLOR_WHITE && color_of(bytes) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);

    nr_freed = 0;
    gc_collect();
    test_cond("full after initial mark: nothing reachable freed", nr_freed == 0);

    /* drop the only reference to indirect1: FULL must collect it now */
    shared->left = NULL;
    nr_freed = 0;
    gc_collect();
    test_cond("full after simulated cycle: unreachable object freed", nr_freed == 1);
}

/* ---- step 8.3: WBBuffer consumption ---- */

#define NR_WB_NODES 259
static Node *wbn[NR_WB_NODES];
static void *wb_bytes; /* BYTES reachable ONLY through a WB record */

/* ---- step 8.4: simulated concurrent mark ---- */

static Node *cn0, *cn1; /* targets unique to the second filled buffer */
static TValue *cov;     /* VALUES block recorded in a filled buffer */
static void *co_bytes;  /* WHITE BYTES recorded in a filled buffer */
static Node *cov_child; /* child reachable ONLY through the VALUES block */

/* ---- step 8.5: Remark (STW-2) ---- */

static RootBox *rm_root; /* permanent root whose child changes after STW-1 */
static Node *rm_root_child, *rm_stack, *rm_stack2, *rm_result, *rm_shadow, *rm_deep;
static Node *rm_filled, *rm_filled2; /* exclusive targets of two filled buffers */
static Node *rm_local0, *rm_local1;  /* exclusive P0/P1 local-record targets */

static void test_wb_consume(void)
{
    /* allocate in GC_DONE (gc_alloc_block asserts it), then stop the world
     * for the simulated phases */
    for (int i = 0; i < NR_WB_NODES; i++) wbn[i] = new_node();
    wbn[0]->left = (Object *)wbn[258]; /* indirect: must stay white */
    /* reachable ONLY through a WB record: WHITE until Remark consumes it */
    wb_bytes = gc_alloc_bytes(16);

    /* a second P joins for the local-buffer part; gc_ready is idempotent */
    nmutators = 2;
    gc_ready();

    /* a real STW-1: roots and G stacks must be marked, otherwise the sweep
     * below would collect the live graph (and main's ks1 cleanup) */
    begin_simulated_cycle();
    int64_t base = wsdq_size(&gc.gray_dq);
    /* the previous test ran real collects: a fresh cycle must zero the
     * per-cycle stats, otherwise gc_sweep would double-count the heap */
    test_cond("wb consume: fresh cycle stats zeroed",
              gc.stats.last.scanned == 0 && gc.stats.last.freed == 0 &&
              gc.stats.last.alive == 0);
    test_cond("wb consume: initial mark rooted the graph",
              color_of(ks1) == GC_COLOR_GRAY && color_of(shared) == GC_COLOR_GRAY &&
              color_of(wb_bytes) == GC_COLOR_WHITE && base == 11);

    gc_switch(GC_CO_MARK);
    test_cond("wb consume: empty filled queue reports no work", gc_consume_filled() == 0);

    /* P0: 257 stores through the production barrier: 256 submitted, 1 local */
    for (int i = 0; i < 257; i++) gc_wb_store_ptr((void **)&shared->left, wbn[i]);
    /* P1 (the test thread plays the owner, world stopped): a second filled
     * buffer overlapping the first plus one UNIQUE target (wbn[257]), then
     * three partial records kept local */
    gc_wb_push(&gc.wbq, &procs[1].wb, wbn[257], &gc.force_full);
    for (int i = 0; i < 255; i++) gc_wb_push(&gc.wbq, &procs[1].wb, wbn[i], &gc.force_full);
    gc_wb_push(&gc.wbq, &procs[1].wb, wbn[0], &gc.force_full); /* overflow: submit B */
    gc_wb_push(&gc.wbq, &procs[1].wb, bytes, &gc.force_full);
    gc_wb_push(&gc.wbq, &procs[1].wb, wb_bytes, &gc.force_full);
    test_cond("wb consume: two buffers pending",
              gc.wbq.filled_head != NULL && gc.wbq.filled_head->next != NULL &&
              procs[0].wb->count == 1 && procs[1].wb->count == 3);

    test_cond("wb consume: first buffer consumed", gc_consume_filled() == 1);
    test_cond("wb consume: recorded targets gray, exactly once",
              color_of(wbn[0]) == GC_COLOR_GRAY && color_of(wbn[255]) == GC_COLOR_GRAY &&
              wsdq_size(&gc.gray_dq) == base + 256);
    test_cond("wb consume: second buffer still pending", gc.wbq.filled_head != NULL);
    test_cond("wb consume: local records untouched in CO_MARK",
              procs[0].wb->count == 1 && procs[1].wb->count == 3 &&
              color_of(wbn[256]) == GC_COLOR_WHITE && color_of(wbn[257]) == GC_COLOR_WHITE &&
              color_of(wb_bytes) == GC_COLOR_WHITE);
    test_cond("wb consume: indirect reference stays white",
              color_of(wbn[258]) == GC_COLOR_WHITE);

    test_cond("wb consume: second buffer consumed", gc_consume_filled() == 1);
    test_cond("wb consume: second buffer dedups, unique target gray",
              wsdq_size(&gc.gray_dq) == base + 257 && color_of(wbn[257]) == GC_COLOR_GRAY);
    test_cond("wb consume: queue drained", gc_consume_filled() == 0);

    /* both consumed buffers went back to the free pool, reset */
    WBBuffer *r1 = gc_wb_take_free(&gc.wbq), *r2 = gc_wb_take_free(&gc.wbq);
    test_cond("wb consume: buffers recycled reset",
              r1 != NULL && r2 != NULL && r1 != r2 && r1->count == 0 && r2->count == 0);
    gc_wb_return(&gc.wbq, r1);
    gc_wb_return(&gc.wbq, r2);

    /* Remark: partial records of BOTH Ps, consumed in place; every record
     * was appended during CO_MARK, nothing is dropped */
    gc_switch(GC_REMARK);
    WBBuffer *b0 = procs[0].wb, *b1 = procs[1].wb;
    gc_consume_local_wbs();
    test_cond("wb consume: local records marked",
              color_of(wbn[256]) == GC_COLOR_GRAY && color_of(wbn[257]) == GC_COLOR_GRAY &&
              color_of(bytes) == GC_COLOR_BLACK && color_of(wb_bytes) == GC_COLOR_BLACK);
    test_cond("wb consume: local buffers reset in place",
              procs[0].wb == b0 && procs[1].wb == b1 && b0->count == 0 && b1->count == 0);
    test_cond("wb consume: gray and black targets not re-enqueued",
              wsdq_size(&gc.gray_dq) == base + 258);
    test_cond("wb consume: no exhaustion", atomic_load(&gc.force_full) == 0);

    /* close the simulated cycle: drain, real sweep, back to DONE */
    gc_scan();
    test_cond("wb consume: drain reaches indirect reference",
              color_of(wbn[258]) == GC_COLOR_BLACK && wsdq_size(&gc.gray_dq) == 0);
    verify_closure("wb consume: VERIFY closure clean, no side effects");
    gc_switch(GC_SWEEP);
    nr_freed = 0;
    gc_sweep();
    test_cond("wb consume: rooted graph survived the sweep",
              nr_freed == 0 && color_of(ks1) == GC_COLOR_WHITE &&
              color_of(shared) == GC_COLOR_WHITE && color_of(bytes) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);
}

static void test_co_mark(void)
{
    /* allocate in GC_DONE; wbn[] is white again after the previous sweep */
    cn0 = new_node();
    cn1 = new_node();
    co_bytes = gc_alloc_bytes(8);
    cov_child = new_node(); /* reachable ONLY through the VALUES block */
    cov = gc_alloc_values(2);
    cov[0] = obj_value((Object *)cov_child);
    cov[1] = int64_value(0);

    begin_simulated_cycle();
    int64_t base = wsdq_size(&gc.gray_dq);
    gc_switch(GC_CO_MARK);

    /* P1 keeps partial records; none of them may be consumed by CO_MARK */
    gc_wb_push(&gc.wbq, &procs[1].wb, bytes, &gc.force_full);
    gc_wb_push(&gc.wbq, &procs[1].wb, wbn[257], &gc.force_full);

    /* empty filled queue terminates even with gray objects and local
     * records pending: neither blocks CO_MARK (docs §3.1) */
    gc_co_mark();
    test_cond("co mark: empty filled terminates, gray does not block",
              gc.wbq.filled_head == NULL && wsdq_size(&gc.gray_dq) == base &&
              procs[1].wb->count == 2);

    /* P0: 257 stores through the production barrier: 256 submitted, 1 local */
    for (int i = 0; i < 257; i++) gc_wb_store_ptr((void **)&shared->left, wbn[i]);
    /* a second filled buffer, built white-box: distinct targets (cn0, cn1,
     * cov, co_bytes) plus duplicates of the first buffer */
    WBBuffer *b = gc_wb_take_free(&gc.wbq);
    test_cond("co mark: free buffer available", b != NULL);
    b->entries[b->count++] = cn0;
    b->entries[b->count++] = cn1;
    b->entries[b->count++] = cov;
    b->entries[b->count++] = co_bytes;
    for (int i = 0; i < 252; i++) b->entries[b->count++] = wbn[i];
    gc_wb_submit(&gc.wbq, b);
    test_cond("co mark: two buffers pending",
              gc.wbq.filled_head != NULL && gc.wbq.filled_head->next != NULL);

    gc_co_mark();
    test_cond("co mark: loop drains every filled buffer", gc.wbq.filled_head == NULL);
    test_cond("co mark: distinct targets across buffers gray",
              color_of(cn0) == GC_COLOR_GRAY && color_of(cn1) == GC_COLOR_GRAY &&
              color_of(wbn[0]) == GC_COLOR_GRAY && color_of(wbn[255]) == GC_COLOR_GRAY);
    test_cond("co mark: gray count exact, duplicates enqueue once",
              wsdq_size(&gc.gray_dq) == base + 259);
    test_cond("co mark: VALUES gray, not expanded",
              color_of(cov) == GC_COLOR_GRAY && color_of(cov_child) == GC_COLOR_WHITE);
    test_cond("co mark: white BYTES blackened in filled buffer",
              color_of(co_bytes) == GC_COLOR_BLACK);
    test_cond("co mark: local records untouched",
              procs[0].wb->count == 1 && procs[1].wb->count == 2 &&
              color_of(wbn[256]) == GC_COLOR_WHITE && color_of(wbn[257]) == GC_COLOR_WHITE);

    /* Remark: local records, then drain to a fixpoint; VALUES expands here.
     * cov_child is reachable ONLY through cov, so its blackening proves the
     * VALUES block was actually expanded (no other path marks it). */
    gc_switch(GC_REMARK);
    gc_consume_local_wbs();
    test_cond("co mark: remark grays local targets",
              color_of(wbn[256]) == GC_COLOR_GRAY && color_of(wbn[257]) == GC_COLOR_GRAY &&
              wsdq_size(&gc.gray_dq) == base + 261);
    gc_scan();
    test_cond("co mark: remark expands VALUES and indirect references",
              color_of(cov) == GC_COLOR_BLACK && color_of(cov_child) == GC_COLOR_BLACK &&
              color_of(wbn[258]) == GC_COLOR_BLACK && wsdq_size(&gc.gray_dq) == 0);
    verify_closure("co mark: VERIFY closure clean, no side effects");
    gc_switch(GC_SWEEP);
    nr_freed = 0;
    gc_sweep();
    test_cond("co mark: rooted graph survived the sweep",
              nr_freed == 0 && color_of(ks1) == GC_COLOR_WHITE &&
              color_of(shared) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);
}

/* force_full early exit (docs §3.1): 8.4 verifies only that gc_co_mark stops
 * without draining and that the flag stays monotonic within the cycle. The
 * full STW fallback protocol is step 8.7; the cycle closure below is test
 * scaffolding (normal Remark + Sweep), NOT the production fallback. */
static void test_co_mark_force_full(void)
{
    begin_simulated_cycle();
    int64_t base = wsdq_size(&gc.gray_dq);
    gc_switch(GC_CO_MARK);

    /* a filled buffer is pending when the pool exhausts */
    WBBuffer *b = gc_wb_take_free(&gc.wbq);
    test_cond("force full: free buffer available", b != NULL);
    b->entries[b->count++] = wbn[258];
    gc_wb_submit(&gc.wbq, b);
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);

    gc_co_mark();
    test_cond("force full: exits without draining",
              gc.wbq.filled_head != NULL && color_of(wbn[258]) == GC_COLOR_WHITE &&
              wsdq_size(&gc.gray_dq) == base);
    test_cond("force full: flag still set after early exit",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 1);

    /* STW cleanup (test scaffolding): abandon the unconsumed filled buffer --
     * drop its records and recycle it so no dangling target survives into the
     * next cycle. The flag stays set throughout (monotonic, docs §3.1). */
    gc_switch(GC_REMARK);
    WBBuffer *abandoned = gc_wb_take_filled(&gc.wbq);
    test_cond("force full: abandoned buffer reclaimed",
              abandoned != NULL && abandoned->count == 1);
    gc_wb_return(&gc.wbq, abandoned);
    test_cond("force full: filled queue emptied, buffer recycled",
              gc.wbq.filled_head == NULL && abandoned->count == 0);
    gc_scan(); /* blacken the rooted graph so Sweep keeps it alive */
    test_cond("force full: flag held through STW cleanup",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 1);
    gc_switch(GC_SWEEP);
    gc_sweep();

    /* only the GC thread clears the flag, at STW cleanup before DONE (§3.1 收尾⑤) */
    atomic_store_explicit(&gc.force_full, 0, memory_order_release);
    gc_switch(GC_DONE);
    test_cond("force full: flag cleared at cycle-end cleanup",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 0);
}

/* Remark (STW-2): collect remaining filled + local WB records, force re-scan
 * roots and every alive G, drain gray_dq to a fixpoint. Two gc_remark calls in
 * one REMARK phase: the first proves delayed expansion + record collection;
 * the second runs with gray_dq EMPTY and every G BLACK, so new root/stack/
 * Task/Shadow targets can only be found by the force re-scan (gc_scan alone
 * would do nothing) -- the anti-false-positive check (docs §3.3). */
static void test_remark(void)
{
    /* allocate in GC_DONE; keep the old referents alive through the new nodes
     * so the sweep below frees nothing */
    rm_root = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(rm_root, &rootbox_type, 0);
    rm_root->child = NULL;
    rm_root_child = new_node();
    rm_stack = new_node();
    rm_result = new_node();
    rm_result->left = (Object *)result;     /* keep result reachable */
    rm_shadow = new_node();
    rm_shadow->left = (Object *)holder_node; /* keep holder_node reachable */
    rm_deep = new_node();
    rm_filled = new_node();
    rm_filled2 = new_node();
    rm_local0 = new_node();
    rm_local1 = new_node();
    rm_stack2 = new_node();
    rm_stack2->left = (Object *)hb; /* keep hb reachable after stack2[1] changes */

    begin_simulated_cycle();
    gc_switch(GC_CO_MARK);

    /* concurrent-phase changes: a deeper chain, a pending filled buffer and a
     * P-local partial record; none of the new targets is marked yet. Use
     * fn->left (indirect2): prior tests overwrote shared->left via the barrier,
     * so indirect1 is no longer rooted. */
    indirect2->left = (Object *)rm_deep;
    WBBuffer *b = gc_wb_take_free(&gc.wbq);
    test_cond("remark: free buffer available", b != NULL);
    b->entries[b->count++] = rm_filled;
    gc_wb_submit(&gc.wbq, b);
    WBBuffer *b2 = gc_wb_take_free(&gc.wbq);
    test_cond("remark: second free buffer available", b2 != NULL);
    b2->entries[b2->count++] = rm_filled2;
    gc_wb_submit(&gc.wbq, b2);
    gc_wb_push(&gc.wbq, &procs[0].wb, rm_local0, &gc.force_full);
    gc_wb_push(&gc.wbq, &procs[1].wb, rm_local1, &gc.force_full);
    test_cond("remark: new targets white before Remark",
              color_of(rm_filled) == GC_COLOR_WHITE && color_of(rm_filled2) == GC_COLOR_WHITE &&
              color_of(rm_local0) == GC_COLOR_WHITE && color_of(rm_local1) == GC_COLOR_WHITE &&
              color_of(rm_deep) == GC_COLOR_WHITE &&
              gc.wbq.filled_head != NULL && gc.wbq.filled_head->next != NULL &&
              procs[0].wb->count == 1 && procs[1].wb->count == 1);

    /* first Remark: collect records + expand the deferred gray closure */
    gc_switch(GC_REMARK);
    gc_remark();
    test_cond("remark: every filled buffer and multi-P local record collected",
              color_of(rm_filled) == GC_COLOR_BLACK && color_of(rm_filled2) == GC_COLOR_BLACK &&
              color_of(rm_local0) == GC_COLOR_BLACK && color_of(rm_local1) == GC_COLOR_BLACK &&
              gc.wbq.filled_head == NULL && procs[0].wb->count == 0 &&
              procs[1].wb->count == 0);
    test_cond("remark: deferred gray closure expanded to a fixpoint",
              color_of(indirect2) == GC_COLOR_BLACK && color_of(rm_deep) == GC_COLOR_BLACK &&
              wsdq_size(&gc.gray_dq) == 0);

    /* everything reachable is now BLACK and gray_dq is empty. Mutate a root, a
     * VM stack slot, a Task field and the ShadowStack; only a force re-scan of
     * the (black) Gs and the (permanent) root can discover them. */
    rm_root->child = (Object *)rm_root_child;
    stack1[0] = obj_value((Object *)rm_stack); /* shared stays via stack2[0] */
    stack2[1] = obj_value((Object *)rm_stack2); /* ks2-exclusive; hb via rm_stack2 */
    ks1->task.result = obj_value((Object *)rm_result);
    shadowed = (Object *)rm_shadow;
    int g0 = g_scans;
    gc_remark();
    test_cond("remark: force re-scan finds new root/stack/task/shadow targets",
              color_of(rm_root_child) == GC_COLOR_BLACK && color_of(rm_stack) == GC_COLOR_BLACK &&
              color_of(rm_stack2) == GC_COLOR_BLACK &&
              color_of(rm_result) == GC_COLOR_BLACK && color_of(rm_shadow) == GC_COLOR_BLACK);
    test_cond("remark: both black Gs force re-scanned exactly once",
              g_scans - g0 == 2 && wsdq_size(&gc.gray_dq) == 0);
    test_cond("remark: queues and local buffers empty after Remark",
              gc.wbq.filled_head == NULL && procs[0].wb->count == 0 &&
              procs[1].wb->count == 0);
    verify_closure("remark: VERIFY closure clean, no side effects");

    gc_switch(GC_SWEEP);
    gc_sweep();
    /* prior tests left alive-but-unrooted white objects (wbn/cn0/...); this
     * cycle does not re-mark them, so they are legitimately freed -- assert
     * survival of the rooted graph directly (WHITE after sweep == was BLACK) */
    test_cond("remark: rooted graph survived the sweep",
              color_of(ks1) == GC_COLOR_WHITE && color_of(shared) == GC_COLOR_WHITE &&
              color_of(rm_root_child) == GC_COLOR_WHITE && color_of(rm_stack) == GC_COLOR_WHITE &&
              color_of(rm_stack2) == GC_COLOR_WHITE &&
              color_of(rm_result) == GC_COLOR_WHITE && color_of(rm_shadow) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);
}

/* ---- step 8.6: G/Task lifecycle across finish() + release_exec() ---- */
static KoalaState *ks3;
static TValue stack3[2];
static RootBox *lc_root;
static Node *lc_holder, *lc_fn, *lc_arg, *lc_result_old, *lc_result_new;
static Node *lc_result_child, *lc_stack_node, *lc_sentinel;
static TValue *args3;

static void test_g_lifecycle(void)
{
    /* allocate in GC_DONE. ks3 starts ONLY scheduler-rooted (in all_g); the
     * holder chain is wired up later so it cannot mask the deferred-gray proof */
    lc_root = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(lc_root, &rootbox_type, 0);
    lc_holder = new_node();
    lc_holder->left = NULL;
    /* root the holder itself from the start so it survives cycle A; it stays
     * EMPTY (left=NULL) until after cycle A, so ks3 is still gray-queue-only */
    lc_root->child = (Object *)lc_holder;
    lc_fn = new_node();
    lc_arg = new_node();
    lc_result_old = new_node();
    lc_result_new = new_node();
    lc_result_child = new_node();
    lc_stack_node = new_node();
    lc_sentinel = new_node();
    lc_result_new->left = (Object *)lc_result_child;
    ks3 = new_g(stack3, 2);
    stack3[0] = obj_value((Object *)lc_stack_node);
    stack3[1] = int64_value(0);
    args3 = malloc(sizeof(TValue));
    args3[0] = obj_value((Object *)lc_arg);
    ks3->task.fn = (Object *)lc_fn;
    ks3->task.args = args3;
    ks3->task.nargs = 1;
    ks3->task.result = obj_value((Object *)lc_result_old);

    /* track frees by pointer; never read a collected slot's header */
    lc_watch_reset();
    lc_watch_add((Object *)ks3);
    lc_watch_add((Object *)lc_result_new);
    lc_watch_add((Object *)lc_result_child);
    lc_watch_add((Object *)lc_fn);
    lc_watch_add((Object *)lc_arg);
    lc_watch_add((Object *)lc_result_old);
    lc_watch_add((Object *)lc_stack_node);
    lc_watch_add((Object *)lc_sentinel);
    lc_watch_add((Object *)lc_holder);

    /* track frees through the GC-level hook (covers G too); restore afterwards */
    void (*prev_on_free)(void *, int, size_t) = gc.hooks.on_free;
    gc.hooks.on_free = lc_on_free;

    /* cycle A: G only scheduler-rooted; finish() + release_exec() mid-cycle */
    begin_simulated_cycle();
    gc_switch(GC_CO_MARK);
    /* Initial Mark force-scanned the active G: itself + every field/stack ref gray */
    test_cond("g lifecycle: Initial Mark grays G and its historical references",
              color_of(ks3) == GC_COLOR_GRAY && color_of(lc_fn) == GC_COLOR_GRAY &&
              color_of(lc_arg) == GC_COLOR_GRAY && color_of(lc_result_old) == GC_COLOR_GRAY &&
              color_of(lc_stack_node) == GC_COLOR_GRAY);

    /* finish(): latest result, then KS_DONE, then leave the scheduler root set
     * (same order as co_g.c finish()) */
    ks3->task.result = obj_value((Object *)lc_result_new);
    ks3->task.state = KS_DONE;
    list_remove(&ks3->task.all_link);
    /* release_exec(): free args, drop frames/shadow, unbind the region */
    free(args3);
    ks3->task.args = NULL;
    ks3->task.nargs = 0;
    ks3->task.fn = NULL;
    ks3->cf = NULL;
    ks3->shadow = NULL;
    ks3->stack_base = ks3->stack_top = ks3->stack_limit = NULL;
    ks3->task.region = NULL;
    /* region reuse: the old stack storage now holds an exclusive white sentinel */
    stack3[0] = obj_value((Object *)lc_sentinel);

    test_cond("g lifecycle: latest result white before Remark",
              color_of(lc_result_new) == GC_COLOR_WHITE &&
              color_of(lc_result_child) == GC_COLOR_WHITE &&
              color_of(lc_sentinel) == GC_COLOR_WHITE);

    gc_switch(GC_REMARK);
    gc_remark();
    /* ks3 left sched.all and has NO holder yet: only its deferred gray entry
     * can expand the latest result and its child. The reused stack is unscanned */
    test_cond("g lifecycle: finished G expanded via deferred gray queue only",
              color_of(ks3) == GC_COLOR_BLACK && color_of(lc_result_new) == GC_COLOR_BLACK &&
              color_of(lc_result_child) == GC_COLOR_BLACK && wsdq_size(&gc.gray_dq) == 0);
    test_cond("g lifecycle: reused region not scanned (sentinel stays white)",
              color_of(lc_sentinel) == GC_COLOR_WHITE);
    /* fields discovered at Initial Mark are floating garbage: scanned black */
    test_cond("g lifecycle: initial-mark fields are floating garbage (black)",
              color_of(lc_fn) == GC_COLOR_BLACK && color_of(lc_arg) == GC_COLOR_BLACK &&
              color_of(lc_result_old) == GC_COLOR_BLACK &&
              color_of(lc_stack_node) == GC_COLOR_BLACK);
    verify_closure("g lifecycle A: VERIFY closure clean (floating allowed)");

    gc_switch(GC_SWEEP);
    gc_sweep();
    /* floating garbage survives THIS cycle; only the never-discovered sentinel
     * is collected. ks3/result survive as floating garbage too (no holder yet) */
    test_cond("g lifecycle: floating garbage survives the finish cycle",
              lc_was_freed((Object *)lc_fn) == 0 && lc_was_freed((Object *)lc_arg) == 0 &&
              lc_was_freed((Object *)lc_result_old) == 0 &&
              lc_was_freed((Object *)lc_stack_node) == 0 &&
              lc_was_freed((Object *)ks3) == 0 && lc_was_freed((Object *)lc_result_new) == 0 &&
              lc_was_freed((Object *)lc_result_child) == 0);
    test_cond("g lifecycle: reused-stack sentinel collected",
              lc_was_freed((Object *)lc_sentinel) == 1);
    test_cond("g lifecycle: empty holder survives cycle A",
              lc_was_freed((Object *)lc_holder) == 0 && color_of(lc_holder) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);

    /* wire the holder chain in GC_DONE: the completed Task now lives ONLY via a
     * normal heap object, no longer a scheduler root */
    lc_holder->left = (Object *)ks3;

    /* cycle B: completed Task reachable only through lc_holder */
    begin_simulated_cycle();
    /* holder is a gray root; ks3 is NOT a scheduler root and stays white until
     * the holder is expanded -- proves the Task lives only via the holder */
    test_cond("g lifecycle: holder gray root, completed Task white before expansion",
              color_of(lc_holder) == GC_COLOR_GRAY && color_of(ks3) == GC_COLOR_WHITE);
    gc_switch(GC_CO_MARK);
    gc_switch(GC_REMARK);
    gc_remark();
    test_cond("g lifecycle: holder-only completed Task marked",
              color_of(ks3) == GC_COLOR_BLACK && color_of(lc_result_new) == GC_COLOR_BLACK &&
              color_of(lc_result_child) == GC_COLOR_BLACK);
    verify_closure("g lifecycle B: VERIFY closure clean, no side effects");
    gc_switch(GC_SWEEP);
    gc_sweep();
    /* last cycle's floating garbage is unreachable now and finally collected */
    test_cond("g lifecycle: floating garbage collected next cycle",
              lc_was_freed((Object *)lc_fn) == 1 && lc_was_freed((Object *)lc_arg) == 1 &&
              lc_was_freed((Object *)lc_result_old) == 1 &&
              lc_was_freed((Object *)lc_stack_node) == 1);
    test_cond("g lifecycle: holder-only Task + result survive",
              lc_was_freed((Object *)ks3) == 0 && lc_was_freed((Object *)lc_result_new) == 0 &&
              lc_was_freed((Object *)lc_result_child) == 0 &&
              color_of(lc_holder) == GC_COLOR_WHITE && color_of(ks2) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);

    /* cycle C: drop the last holder reference -> completed Task fully unreachable */
    begin_simulated_cycle();
    gc_switch(GC_CO_MARK);
    lc_holder->left = NULL;
    gc_switch(GC_REMARK);
    gc_remark();
    test_cond("g lifecycle: unreachable completed Task not marked",
              color_of(ks3) == GC_COLOR_WHITE && color_of(lc_result_new) == GC_COLOR_WHITE);
    verify_closure("g lifecycle C: VERIFY closure clean, no side effects");
    gc_switch(GC_SWEEP);
    gc_sweep();
    test_cond("g lifecycle: unreachable completed Task + result collected",
              lc_was_freed((Object *)ks3) == 1 && lc_was_freed((Object *)lc_result_new) == 1 &&
              lc_was_freed((Object *)lc_result_child) == 1 &&
              color_of(lc_holder) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);

    gc.hooks.on_free = prev_on_free;
}
/* force_full full-STW fallback (docs §3.1, step 8.7): abandon the concurrent
 * mark result (filled buffers + P-local records + deferred gray queue), reset
 * ordinary AND large object colors to WHITE, then re-mark from scratch under
 * GC_FULL and sweep. Exclusive targets per mechanism prove the re-mark -- not
 * a stale concurrent color -- decides reachability:
 *   - fb_child_new / fb_lchild are wired AFTER Initial Mark, so only a fresh
 *     re-scan of the (reset) ordinary / large parent can discover them;
 *   - fb_dead_gray sits in gray_dq, fb_dead_black / fb_dead_large are manually
 *     blackened: all unreachable, must be reset and collected;
 *   - fb_wb1 / fb_wb2 live only in abandoned buffers: never consumed.
 * force_full stays set until cycle-end cleanup (monotonic, docs §3.1 收尾⑤). */
static void test_force_full_fallback(void)
{
    /* allocate in GC_DONE */
    RootBox *fb_root = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(fb_root, &rootbox_type, 0);
    Holder *fb_lholder = gc_alloc_perm(sizeof(Holder), 1);
    INIT_OBJECT_HEAD(fb_lholder, &holder_type, 0);
    Node *fb_alive = new_node();
    Node *fb_child_new = new_node();
    TValue *fb_lvalues = gc_alloc_values(512); /* 8KB > GC_SMALL_MAX: large */
    for (int i = 0; i < 512; i++) fb_lvalues[i] = int64_value(0);
    Node *fb_lchild = new_node();
    Node *fb_dead_gray = new_node();
    Node *fb_dead_black = new_node();
    TValue *fb_dead_large = gc_alloc_values(512);
    for (int i = 0; i < 512; i++) fb_dead_large[i] = int64_value(0);
    Node *fb_wb1 = new_node();
    Node *fb_wb2 = new_node();
    fb_root->child = (Object *)fb_alive;
    fb_lholder->block = fb_lvalues;
    /* a FREE slot: color reset must skip it (header color stays 0) */
    Node *fb_free = new_node();
    gc_free(GC_HEADER(fb_free));

    /* track frees by pointer (covers large VALUES too); restore the hook after */
    lc_watch_reset();
    lc_watch_add((Object *)fb_alive);
    lc_watch_add((Object *)fb_child_new);
    lc_watch_add((Object *)fb_lvalues);
    lc_watch_add((Object *)fb_lchild);
    lc_watch_add((Object *)fb_dead_gray);
    lc_watch_add((Object *)fb_dead_black);
    lc_watch_add((Object *)fb_dead_large);
    lc_watch_add((Object *)fb_wb1);
    lc_watch_add((Object *)fb_wb2);
    void (*prev_on_free)(void *, int, size_t) = gc.hooks.on_free;
    gc.hooks.on_free = lc_on_free;

    begin_simulated_cycle(); /* Initial Mark grays fb_alive / fb_lvalues via roots */
    gc_scan();               /* real blackening: rooted graph BLACK, gray_dq empty */
    gc_switch(GC_CO_MARK);

    /* new references wired AFTER Initial Mark + scan: exclusive, undiscovered */
    fb_alive->left = (Object *)fb_child_new;
    fb_lvalues[0] = obj_value((Object *)fb_lchild);
    /* unreachable black allocations: black WITHOUT a gray-queue entry */
    GC_HEADER(fb_dead_black)->color = GC_COLOR_BLACK;
    GC_HEADER(fb_dead_large)->color = GC_COLOR_BLACK;
    /* an unreachable deferred gray object: must be dropped, never expanded */
    gc_mark(fb_dead_gray);
    /* two pending filled buffers + one P-local record each: all abandoned */
    WBBuffer *b1 = gc_wb_take_free(&gc.wbq);
    WBBuffer *b2 = gc_wb_take_free(&gc.wbq);
    test_cond("fallback: free buffers available", b1 != NULL && b2 != NULL);
    if (b1 && b2) {
        b1->entries[b1->count++] = fb_wb1;
        b2->entries[b2->count++] = fb_wb2;
        gc_wb_submit(&gc.wbq, b1);
        gc_wb_submit(&gc.wbq, b2);
    }
    gc_wb_push(&gc.wbq, &procs[0].wb, fb_wb1, &gc.force_full);
    gc_wb_push(&gc.wbq, &procs[1].wb, fb_wb2, &gc.force_full);
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);

    test_cond("fallback: concurrent state set up",
              color_of(fb_alive) == GC_COLOR_BLACK && color_of(fb_lvalues) == GC_COLOR_BLACK &&
              color_of(fb_child_new) == GC_COLOR_WHITE && color_of(fb_lchild) == GC_COLOR_WHITE &&
              color_of(fb_dead_gray) == GC_COLOR_GRAY && wsdq_size(&gc.gray_dq) == 1 &&
              gc.wbq.filled_head != NULL && procs[0].wb->count == 1 && procs[1].wb->count == 1);

    /* STW-2 fallback: abandon the concurrent result */
    WBBuffer *lb0 = procs[0].wb, *lb1 = procs[1].wb;
    gc_switch(GC_REMARK);
    gc_abandon_mark();
    test_cond("fallback: filled queue abandoned, locals cleared, gray dropped",
              gc.wbq.filled_head == NULL && gc.wbq.filled_tail == NULL &&
              procs[0].wb->count == 0 && procs[1].wb->count == 0 && wsdq_size(&gc.gray_dq) == 0);
    test_cond("fallback: P-local buffers kept in place (ownership unchanged)",
              procs[0].wb == lb0 && procs[1].wb == lb1);
    WBBuffer *r1 = gc_wb_take_free(&gc.wbq), *r2 = gc_wb_take_free(&gc.wbq);
    test_cond("fallback: abandoned buffers recycled reset",
              r1 != NULL && r2 != NULL && r1->count == 0 && r2->count == 0 &&
              ((r1 == b1 && r2 == b2) || (r1 == b2 && r2 == b1)));
    if (r1) gc_wb_return(&gc.wbq, r1);
    if (r2) gc_wb_return(&gc.wbq, r2);
    test_cond("fallback: abandoned records not consumed, gray not expanded",
              color_of(fb_wb1) == GC_COLOR_WHITE && color_of(fb_wb2) == GC_COLOR_WHITE &&
              color_of(fb_dead_gray) == GC_COLOR_GRAY);
    test_cond("fallback: force_full held through abandon",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 1);

    /* reset ordinary + large colors; perm/root untouched. A perm root is forced
     * BLACK here: reset must NOT touch it (perm blocks are off the span/large
     * lists), proving the boundary rather than a trivial white->white check */
    GC_HEADER(fb_root)->color = GC_COLOR_BLACK;
    gc_reset_mark_colors();
    test_cond("fallback: ordinary + large black/gray reset to white",
              color_of(fb_alive) == GC_COLOR_WHITE && color_of(fb_lvalues) == GC_COLOR_WHITE &&
              color_of(fb_dead_black) == GC_COLOR_WHITE &&
              color_of(fb_dead_large) == GC_COLOR_WHITE && color_of(bytes) == GC_COLOR_WHITE &&
              color_of(fb_dead_gray) == GC_COLOR_WHITE);
    test_cond("fallback: perm root untouched by reset (stays black)",
              color_of(fb_root) == GC_COLOR_BLACK && color_of(fb_lholder) == GC_COLOR_WHITE);
    test_cond("fallback: FREE slot not reset", color_of(fb_free) == 0);
    GC_HEADER(fb_root)->color = GC_COLOR_WHITE;

    /* full STW re-mark from scratch (GC_FULL, like gc_do_collect) */
    gc_switch(GC_FULL);
    gc_mark_roots();
    gc_scan();
    test_cond("fallback: re-mark finds new child of reset ordinary object",
              color_of(fb_alive) == GC_COLOR_BLACK && color_of(fb_child_new) == GC_COLOR_BLACK);
    test_cond("fallback: re-mark expands large VALUES, finds new child",
              color_of(fb_lvalues) == GC_COLOR_BLACK && color_of(fb_lchild) == GC_COLOR_BLACK);
    test_cond("fallback: BYTES re-blackened by re-mark", color_of(bytes) == GC_COLOR_BLACK);
    test_cond("fallback: unreachable stay white after re-mark",
              color_of(fb_dead_gray) == GC_COLOR_WHITE && color_of(fb_dead_black) == GC_COLOR_WHITE &&
              color_of(fb_dead_large) == GC_COLOR_WHITE && color_of(fb_wb1) == GC_COLOR_WHITE &&
              color_of(fb_wb2) == GC_COLOR_WHITE);
    test_cond("fallback: force_full still set before sweep",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 1);
    verify_closure("fallback: VERIFY validates the FULL re-mark result");

    gc_sweep();
    test_cond("fallback: unreachable gray/black/large + abandoned targets collected",
              lc_was_freed((Object *)fb_dead_gray) == 1 && lc_was_freed((Object *)fb_dead_black) == 1 &&
              lc_was_freed((Object *)fb_dead_large) == 1 && lc_was_freed((Object *)fb_wb1) == 1 &&
              lc_was_freed((Object *)fb_wb2) == 1);
    test_cond("fallback: reachable ordinary/large + new children survive",
              lc_was_freed((Object *)fb_alive) == 0 && lc_was_freed((Object *)fb_child_new) == 0 &&
              lc_was_freed((Object *)fb_lvalues) == 0 && lc_was_freed((Object *)fb_lchild) == 0);

    /* cycle-end cleanup: only the GC thread clears force_full, then DONE */
    test_cond("fallback: force_full held through sweep",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 1);
    atomic_store_explicit(&gc.force_full, 0, memory_order_release);
    gc_switch(GC_DONE);
    test_cond("fallback: force_full cleared at cycle end",
              atomic_load_explicit(&gc.force_full, memory_order_acquire) == 0);
    test_cond("fallback: queues empty for next cycle",
              gc.wbq.filled_head == NULL && wsdq_size(&gc.gray_dq) == 0 &&
              procs[0].wb->count == 0 && procs[1].wb->count == 0);

    /* a normal CMS cycle afterwards must work on the clean state: the rooted
     * ordinary/large graph and its new children survive, no residue leaks in */
    begin_simulated_cycle();
    gc_switch(GC_CO_MARK);
    gc_switch(GC_REMARK);
    gc_remark();
    test_cond("fallback: next normal cycle re-marks the rooted graph",
              color_of(fb_alive) == GC_COLOR_BLACK && color_of(fb_child_new) == GC_COLOR_BLACK &&
              color_of(fb_lvalues) == GC_COLOR_BLACK && color_of(fb_lchild) == GC_COLOR_BLACK);
    verify_closure("fallback: next normal cycle VERIFY closure clean");
    gc_switch(GC_SWEEP);
    gc_sweep();
    test_cond("fallback: next normal cycle keeps the rooted graph alive",
              lc_was_freed((Object *)fb_alive) == 0 && lc_was_freed((Object *)fb_lvalues) == 0);
    gc_switch(GC_DONE);

    gc.hooks.on_free = prev_on_free;
}

/* an object type with no _mark: the collector must default-defer it (gray on
 * discovery, black on scan, no expansion) — docs §3.5 unknown-type rule */
static TypeObject l3_unknown_type = {
    .name = "L3Unknown",
};

/* L3 mark closure (step 8.8): one exclusive graph spanning ordinary / VALUES /
 * BYTES / unknown-type blocks, a cycle, a shared block and a write-barrier
 * deferred target. Proves Initial Mark defers, CO_MARK consumes the barrier
 * without expanding gray, Remark reaches a fixpoint, and the independent STW
 * VERIFY confirms the closure with no side effects (floating garbage allowed). */
static void test_l3_closure(void)
{
    RootBox *l3_root = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(l3_root, &rootbox_type, 0);
    Node *a = new_node();
    Node *b = new_node();
    Node *c = new_node();
    Node *e = new_node();
    Node *f = new_node();
    Node *h = new_node();
    Node *unknown = gc_alloc(sizeof(Node));
    INIT_OBJECT_HEAD(unknown, &l3_unknown_type, 0);
    TValue *vals = gc_alloc_values(2);
    void *l3_bytes = gc_alloc_bytes(16);
    Node *floating = new_node();
    l3_root->child = (Object *)a;
    a->left = (Object *)vals;     /* VALUES: whole block deferred */
    a->right = (Object *)e;
    vals[0] = obj_value((Object *)b);
    vals[1] = obj_value((Object *)unknown);
    b->left = (Object *)c;
    b->right = (Object *)l3_bytes;
    c->left = (Object *)a;        /* cycle back to a */
    c->right = (Object *)unknown; /* shared unknown block */
    e->left = (Object *)vals;     /* shared VALUES block */
    f->left = (Object *)h;        /* discovered only through the write barrier */

    void (*prev_on_free)(void *, int, size_t) = gc.hooks.on_free;
    gc.hooks.on_free = lc_on_free;
    lc_watch_reset();
    lc_watch_add((Object *)b);
    lc_watch_add((Object *)f);
    lc_watch_add((Object *)h);
    lc_watch_add((Object *)floating);

    /* STW-1 Initial Mark: root child grayed, nothing recursively expanded */
    begin_simulated_cycle();
    test_cond("l3: Initial Mark grays root child, defers the rest",
              color_of(a) == GC_COLOR_GRAY && color_of(vals) == GC_COLOR_WHITE &&
              color_of(b) == GC_COLOR_WHITE && color_of(e) == GC_COLOR_WHITE &&
              color_of(unknown) == GC_COLOR_WHITE);
    gc_switch(GC_CO_MARK);

    /* a filled barrier buffer carries f and the unknown-type block: CO_MARK
     * grays both on discovery but expands neither child, and the deferred gray
     * graph does not block CO_MARK termination */
    WBBuffer *b1 = gc_wb_take_free(&gc.wbq);
    test_cond("l3: free buffer available", b1 != NULL);
    if (b1) {
        b1->entries[b1->count++] = (Object *)f;
        b1->entries[b1->count++] = (Object *)unknown;
        gc_wb_submit(&gc.wbq, b1);
    }
    gc_co_mark();
    test_cond("l3: CO_MARK consumes the barrier, gray deferred not expanded",
              color_of(f) == GC_COLOR_GRAY && color_of(h) == GC_COLOR_WHITE &&
              color_of(unknown) == GC_COLOR_GRAY &&
              color_of(vals) == GC_COLOR_WHITE && gc.wbq.filled_head == NULL);

    /* STW-2 Remark: drain to a fixpoint over the cycle / shared / VALUES / unknown */
    gc_switch(GC_REMARK);
    gc_remark();
    test_cond("l3: Remark forms the full reachable closure",
              color_of(a) == GC_COLOR_BLACK && color_of(b) == GC_COLOR_BLACK &&
              color_of(c) == GC_COLOR_BLACK && color_of(e) == GC_COLOR_BLACK &&
              color_of(f) == GC_COLOR_BLACK && color_of(h) == GC_COLOR_BLACK &&
              color_of(vals) == GC_COLOR_BLACK && color_of(unknown) == GC_COLOR_BLACK &&
              color_of(l3_bytes) == GC_COLOR_BLACK && wsdq_size(&gc.gray_dq) == 0);
    verify_closure("l3: VERIFY closure clean, no side effects");

    /* an unreachable black block is floating garbage: VERIFY allows and keeps
     * it. After Remark the ONLY floating blocks are the barrier-only f/h (no
     * root path); every other black block is root-reachable. Assert the exact
     * baseline, then the +1 from blackening one more unreachable block. */
    GCVerifyStats st0, st1;
    gc_verify(&st0);
    test_cond("l3: VERIFY counts exactly barrier-only f/h as floating", st0.floating == 2);
    GC_HEADER(floating)->color = GC_COLOR_BLACK;
    gc_verify(&st1);
    test_cond("l3: VERIFY counts exactly the newly blackened floating block",
              st1.floating == 3 && st1.floating == st0.floating + 1);
    test_cond("l3: VERIFY leaves colors unchanged",
              color_of(a) == GC_COLOR_BLACK && color_of(floating) == GC_COLOR_BLACK);

    gc_switch(GC_SWEEP);
    gc_sweep();
    test_cond("l3: closure survives sweep, floating kept this cycle",
              lc_was_freed((Object *)b) == 0 && lc_was_freed((Object *)f) == 0 &&
              lc_was_freed((Object *)h) == 0 &&
              lc_was_freed((Object *)floating) == 0 && color_of(a) == GC_COLOR_WHITE);
    gc_switch(GC_DONE);

    /* next cycle: the rooted closure is re-marked and survives; the barrier-only
     * f/h and the floating block are now white-unreachable and finally collected
     * (the consumed barrier record does not persist across cycles) */
    begin_simulated_cycle();
    gc_switch(GC_CO_MARK);
    gc_switch(GC_REMARK);
    gc_remark();
    verify_closure("l3: next cycle VERIFY closure clean");
    gc_switch(GC_SWEEP);
    gc_sweep();
    test_cond("l3: next cycle keeps the rooted closure alive",
              lc_was_freed((Object *)b) == 0 && color_of(a) == GC_COLOR_WHITE);
    test_cond("l3: next cycle collects the barrier-only f/h",
              lc_was_freed((Object *)f) == 1 && lc_was_freed((Object *)h) == 1);
    test_cond("l3: next cycle collects the floating block",
              lc_was_freed((Object *)floating) == 1);
    gc_switch(GC_DONE);

    gc.hooks.on_free = prev_on_free;
}

/* ---- step 9.10: a G created during GC_CO_MARK (docs §3.4 / §3.4.1) ---- */

/* the newest record of P0's NewBlackBuffer, NULL when empty */
static void *nb_last(void)
{
    NewBlackBuffer *nb = procs[0].nb;
    if (!nb || !nb->tail || nb->tail->count == 0) return NULL;
    return nb->tail->entries[nb->tail->count - 1];
}

/* spawn-like creation inside the concurrent window: allocate (black and
 * registered), initialize Task fields and stack with no safepoint, and only
 * then publish to the scheduler root set (allocation-initialize-publish) */
static KoalaState *spawn_comark(TValue *stack, Node *fn_, TValue *args_, int nargs_, Node *res,
                                Node *grp, Node *slot0)
{
    size_t before = gc_nb_count(procs[0].nb);
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    int registered = gc_nb_count(procs[0].nb) == before + 1 && nb_last() == ks;
    test_cond("new g: CO_MARK allocation black and registered on its P",
              color_of(ks) == GC_COLOR_BLACK && registered);
    memset(ks, 0, sizeof(*ks));
    INIT_OBJECT_HEAD(ks, &g_type, 0);
    ks->task.fn = (Object *)fn_;
    ks->task.args = args_;
    ks->task.nargs = nargs_; /* final before publish: no fix-up afterwards */
    ks->task.result = obj_value((Object *)res);
    ks->task.group = (struct _GroupObject *)grp;
    stack[0] = obj_value((Object *)slot0);
    stack[1] = nil_value;
    ks->stack_base = stack;
    ks->stack_top = stack + 2;
    list_push_back(&all_g, &ks->task.all_link);
    return ks;
}

static TValue ng_stack1[2], ng_stack2[2];

static void test_new_g_comark(void)
{
    void (*prev_on_free)(void *, int, size_t) = gc.hooks.on_free;
    gc.hooks.on_free = lc_on_free;
    lc_watch_reset();
    proc_id = 0;

    /* old white objects reachable ONLY through the G created below */
    Node *n_fn = new_node();
    Node *n_arg = new_node();
    Node *n_res = new_node();
    Node *n_grp = new_node();
    Node *n_stack = new_node();
    TValue *n_args = malloc(sizeof(TValue));
    n_args[0] = obj_value((Object *)n_arg);
    lc_watch_add((Object *)n_fn);
    lc_watch_add((Object *)n_arg);
    lc_watch_add((Object *)n_res);
    lc_watch_add((Object *)n_grp);
    lc_watch_add((Object *)n_stack);

    /* cycle A, normal path: STW-1 runs before the G exists */
    double start = gc_cms_begin();
    KoalaState *g1 = spawn_comark(ng_stack1, n_fn, n_args, 1, n_res, n_grp, n_stack);
    Node *n_child = new_node(); /* new-black child stored in the stack */
    ng_stack1[1] = obj_value((Object *)n_child);
    lc_watch_add((Object *)g1);
    lc_watch_add((Object *)n_child);
    test_cond("new g: old references still white before Remark",
              color_of(n_fn) == GC_COLOR_WHITE && color_of(n_arg) == GC_COLOR_WHITE &&
              color_of(n_stack) == GC_COLOR_WHITE);
    int fb = gc_cms_finish_mark();
    test_cond("new g: Remark force-scans Task fields and stack",
              fb == 0 && color_of(n_fn) == GC_COLOR_BLACK && color_of(n_arg) == GC_COLOR_BLACK &&
              color_of(n_res) == GC_COLOR_BLACK && color_of(n_grp) == GC_COLOR_BLACK &&
              color_of(n_stack) == GC_COLOR_BLACK && color_of(n_child) == GC_COLOR_BLACK);
    verify_closure("new g: VERIFY closure clean after Remark");
    gc_cms_finish(start);
    int alive = 1;
    for (int i = 0; i < lc_watch_n; i++) alive = alive && lc_freed[i] == 0;
    test_cond("new g: G and every referenced object survive the sweep", alive);
    test_cond("new g: no registration left for the next cycle",
              gc_nb_count(procs[0].nb) == 0 && gc_nb_count(procs[1].nb) == 0);

    /* cycle B, full fallback: a second G is created, then force_full */
    Node *n_old2 = new_node();
    lc_watch_add((Object *)n_old2);
    start = gc_cms_begin();
    KoalaState *g2 = spawn_comark(ng_stack2, n_fn, NULL, 0, n_res, NULL, n_old2);
    Node *n_dead = new_node(); /* new-black, never referenced */
    lc_watch_add((Object *)g2);
    lc_watch_add((Object *)n_dead);
    atomic_store_explicit(&gc.force_full, 1, memory_order_release);
    fb = gc_cms_finish_mark();
    test_cond("new g: fallback re-mark reaches the new G's stack",
              fb == 1 && color_of(g2) == GC_COLOR_BLACK && color_of(n_old2) == GC_COLOR_BLACK);
    verify_closure("new g: VERIFY validates the fallback re-mark");
    gc_cms_finish(start);
    test_cond("new g: fallback frees the unreferenced new-black, keeps both G",
              lc_was_freed((Object *)n_dead) == 1 && lc_was_freed((Object *)g2) == 0 &&
              lc_was_freed((Object *)n_old2) == 0 && lc_was_freed((Object *)g1) == 0);

    /* both G finish and leave the scheduler: the next cycle collects them */
    list_remove(&g1->task.all_link);
    list_remove(&g2->task.all_link);
    g1->task.args = NULL;
    g1->task.nargs = 0;
    free(n_args);
    start = gc_cms_begin();
    gc_cms_finish_mark();
    verify_closure("new g: VERIFY clean after the G retire");
    gc_cms_finish(start);
    int gone = 1;
    for (int i = 0; i < lc_watch_n; i++) gone = gone && lc_freed[i] == 1;
    test_cond("new g: retired G and everything only they held are collected", gone);

    gc.hooks.on_free = prev_on_free;
}

/* A G created in GC_CO_MARK that finishes and leaves the scheduler before
 * STW-2: the scheduler re-scan no longer sees it, so only the NewBlackBuffer
 * force-scan can expand it and keep its Task result alive this cycle. */
static void test_new_g_nb_only(void)
{
    void (*prev_on_free)(void *, int, size_t) = gc.hooks.on_free;
    gc.hooks.on_free = lc_on_free;
    lc_watch_reset();
    proc_id = 0;

    Node *res = new_node(); /* old white, referenced only by the G's result */
    lc_watch_add((Object *)res);
    double start = gc_cms_begin();
    KoalaState *g = spawn_comark(ng_stack1, NULL, NULL, 0, res, NULL, NULL);
    lc_watch_add((Object *)g);
    /* finish(): leave the scheduler root set and drop the exec region */
    list_remove(&g->task.all_link);
    g->task.state = KS_DONE;
    g->stack_base = g->stack_top = NULL;
    ng_stack1[0] = nil_value;
    test_cond("nb-only g: retired before STW-2, result still white",
              color_of(g) == GC_COLOR_BLACK && color_of(res) == GC_COLOR_WHITE);
    int fb = gc_cms_finish_mark();
    test_cond("nb-only g: NB force-scan alone marks the Task result",
              fb == 0 && color_of(res) == GC_COLOR_BLACK);
    verify_closure("nb-only g: VERIFY closure clean (floating allowed)");
    gc_cms_finish(start);
    test_cond("nb-only g: G and result survive as floating garbage",
              lc_was_freed((Object *)g) == 0 && lc_was_freed((Object *)res) == 0);

    start = gc_cms_begin();
    gc_cms_finish_mark();
    verify_closure("nb-only g: next cycle VERIFY clean");
    gc_cms_finish(start);
    test_cond("nb-only g: next cycle collects the unreferenced G and result",
              lc_was_freed((Object *)g) == 1 && lc_was_freed((Object *)res) == 1);

    gc.hooks.on_free = prev_on_free;
}

int main(void)
{
    gc_init();
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    init_list(&all_g);
    gc_ready();

    build_graph();
    test_initial_mark();
    test_remark_drain();
    test_full_after();
    test_wb_consume();
    test_co_mark();
    test_co_mark_force_full();
    test_remark();
    test_g_lifecycle();
    test_force_full_fallback();
    test_l3_closure();
    test_new_g_comark();
    test_new_g_nb_only();

    free(args);
    ks1->task.args = NULL;
    ks1->task.nargs = 0;
    gc_fini();
    test_report();
    return 0;
}