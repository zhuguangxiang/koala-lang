/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Write-barrier primitives, record-level (issue gh-146 step 2.1).
 *
 * White-box: the collector source is included so the test can drive its phase
 * (gc_switch) and colors directly, with no production test hook. The state
 * machine (step 3) is not wired yet, so GC_CO_MARK is forced here only to
 * exercise the barrier's active path; production stays on the stw path, where
 * the state never reaches CO_MARK and every barrier degrades to a plain store.
 *
 * The co accessors are stubbed locally (as test_gc.c), no VM / co sources are
 * linked. Objects are allocated before CO_MARK is forced: gc_alloc asserts the
 * idle phase, and the barrier itself never allocates GC memory.
 */
#include "../../src/runtime/gc_cms.c"
#include "listobj.h"
#include "testhelp.h"
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

/*---------------------------------------------------------------------------+
 |   Local co stubs (as test_gc.c): one P, no alive G                          |
 +---------------------------------------------------------------------------*/

#define MAX_PROCS 4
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

/* no frozen G stacks in these record-level tests */
int kl_g_claim_frozen(KoalaState **out, int max, uint32_t snap_epoch)
{
    (void)out;
    (void)max;
    (void)snap_epoch;
    return 0;
}

/* gc_mark_value skips type objects; the collector references type_type */
TypeObject type_type;

/* a shade target: an ordinary object with one reference field */
typedef struct _Node {
    OBJECT_HEAD
    Object *ref;
} Node;

static void node_mark(Object *self) { gc_mark(((Node *)self)->ref); }
static TypeObject node_type = { .name = "Node", ._mark = node_mark };

static Node *new_node(void)
{
    Node *n = gc_alloc(sizeof(Node));
    INIT_OBJECT_HEAD(n, &node_type, 0);
    return n;
}

/* step 2.2: a koala instance = OBJECT_HEAD + TValue fields[]; it is the blk */
static TypeObject inst_type = { .name = "Inst" };

static InstObject *new_inst(int nfields)
{
    InstObject *inst = gc_alloc(sizeof(InstObject) + nfields * sizeof(TValue));
    INIT_OBJECT_HEAD(inst, &inst_type, nfields);
    for (int i = 0; i < nfields; i++) inst->fields[i] = nil_value;
    return inst;
}

/* step 2.3: a list view = OBJECT_HEAD + start/end/capacity + array (VALUES blk) */
static TypeObject test_list_type = { .name = "TList" };

static ListObject *new_list_view(TValue *arr, size_t start, size_t end, size_t cap)
{
    ListObject *l = gc_alloc(sizeof(ListObject));
    INIT_OBJECT_HEAD(l, &test_list_type, 0);
    l->array = arr;
    l->start = start;
    l->end = end;
    l->capacity = cap;
    return l;
}

static void setup(void)
{
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    init_list(&all_g);
    gc_init();
}

static void teardown(void)
{
    gc_switch(GC_DONE);
    gc_fini();
}

/* hand the current P's records to the filled queue and drain them into out */
static int drain_records(void **out, int max)
{
    gc_wb_flush(&kl_p_current()->wb);

    int n = 0;
    WBCache *wb;
    while ((wb = gc_wb_take_filled())) {
        for (int i = 0; i < wb->n && n < max; i++) out[n++] = wb->objs[i];
        gc_wb_return(wb);
    }
    return n;
}

/*---------------------------------------------------------------------------+
 |   Tests                                                                   |
 +---------------------------------------------------------------------------*/

/* outside CO_MARK the barrier is a plain store and records nothing */
static void test_plain_store(void)
{
    setup();
    TValue *host = gc_alloc_values(2);
    Node *old = new_node();
    Node *nw = new_node();
    host[0] = obj_value(old);

    gc_wb_store(host, &host[0], obj_value(nw));

    void *rec[8];
    test_cond("plain: store writes the new value", host[0].obj == (Object *)nw);
    test_cond("plain: no record outside CO_MARK", drain_records(rec, 8) == 0);
    teardown();
}

/* CO_MARK + white scan unit: shade the old ref, then seqlock-store the new */
static void test_shade_record(void)
{
    setup();
    TValue *host = gc_alloc_values(2);
    Node *old = new_node();
    Node *nw = new_node();
    host[0] = obj_value(old);

    gc_switch(GC_CO_MARK);
    gc_wb_store(host, &host[0], obj_value(nw));

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("shade: new value published", host[0].obj == (Object *)nw);
    test_cond("shade: tag restored after seqlock", host[0].tag == TAG_OBJECT);
    test_cond("shade: one record", n == 1);
    test_cond("shade: record is the old ref", n == 1 && rec[0] == old);
    teardown();
}

/* a black scan unit is fully scanned: its old refs need no shade */
static void test_black_host_skip(void)
{
    setup();
    TValue *host = gc_alloc_values(2);
    Node *old = new_node();
    Node *nw = new_node();
    host[0] = obj_value(old);
    GC_COLOR_SET(GC_HEADER(host), GC_COLOR_BLACK);

    gc_switch(GC_CO_MARK);
    gc_wb_store(host, &host[0], obj_value(nw));

    void *rec[8];
    test_cond("black: store still writes", host[0].obj == (Object *)nw);
    test_cond("black: no record for a black unit", drain_records(rec, 8) == 0);
    teardown();
}

/* a scalar old value carries no reference: nothing to shade */
static void test_scalar_no_record(void)
{
    setup();
    TValue *host = gc_alloc_values(2);
    host[0] = int64_value(42);

    gc_switch(GC_CO_MARK);
    gc_wb_store(host, &host[0], int64_value(7));

    void *rec[8];
    test_cond("scalar: new value written", host[0].ival == 7);
    test_cond("scalar: no record", drain_records(rec, 8) == 0);
    teardown();
}

/* gc_wb_values_move shades the destination's old range, then copies */
static void test_gc_wb_values_move(void)
{
    setup();
    TValue *host = gc_alloc_values(4);
    Node *a = new_node();
    Node *b = new_node();
    Node *c = new_node();
    Node *d = new_node();
    host[0] = obj_value(a);
    host[1] = obj_value(b);
    TValue src[2] = { obj_value(c), obj_value(d) };

    gc_switch(GC_CO_MARK);
    gc_wb_values_move(host, &host[0], src, 2);

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("move: destination copied", host[0].obj == (Object *)c && host[1].obj == (Object *)d);
    test_cond("move: two old refs shaded", n == 2);
    test_cond("move: records are the old range", n == 2 && rec[0] == a && rec[1] == b);
    teardown();
}

/* store_ptr shades the old storage block and release-publishes the new one */
static void test_store_ptr(void)
{
    setup();
    Node *owner = new_node();
    void *old_storage = gc_alloc_values(2);
    void *new_storage = gc_alloc_values(2);
    void *slot = old_storage;

    gc_switch(GC_CO_MARK);
    gc_wb_store_ptr(owner, &slot, new_storage);

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("store_ptr: new pointer published", slot == new_storage);
    test_cond("store_ptr: old storage shaded", n == 1 && rec[0] == old_storage);
    teardown();
}

/* explicit single-block shade */
static void test_shade_ptr(void)
{
    setup();
    void *blk = gc_alloc_values(2);

    gc_switch(GC_CO_MARK);
    gc_wb_shade_ptr(blk);

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("shade_ptr: one record", n == 1);
    test_cond("shade_ptr: record is the block", n == 1 && rec[0] == blk);
    teardown();
}

/* explicit batch shade records the old values without writing */
static void test_shade_batch(void)
{
    setup();
    TValue *host = gc_alloc_values(2);
    Node *a = new_node();
    Node *b = new_node();
    host[0] = obj_value(a);
    host[1] = obj_value(b);

    gc_switch(GC_CO_MARK);
    gc_wb_shade(host, host, 2);

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("shade: values untouched", host[0].obj == (Object *)a && host[1].obj == (Object *)b);
    test_cond("shade: two records", n == 2);
    test_cond("shade: records are the range", n == 2 && rec[0] == a && rec[1] == b);
    teardown();
}

/* step 2.2: white instance shades the old field ref (off > 0); black skips */
static void test_instance_field_store(void)
{
    setup();
    InstObject *inst = new_inst(2);
    InstObject *black = new_inst(2);
    Node *old = new_node();
    Node *nw = new_node();
    Node *old2 = new_node();
    Node *nw2 = new_node();
    inst->fields[1] = obj_value(old);
    black->fields[1] = obj_value(old2);
    GC_COLOR_SET(GC_HEADER(black), GC_COLOR_BLACK);

    gc_switch(GC_CO_MARK);
    gc_wb_store(inst, &inst->fields[1], obj_value(nw));
    gc_wb_store(black, &black->fields[1], obj_value(nw2));

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("inst: white field published", inst->fields[1].obj == (Object *)nw);
    test_cond("inst: black field published", black->fields[1].obj == (Object *)nw2);
    test_cond("inst: only white instance shades old", n == 1 && rec[0] == old);
    teardown();
}

/*
 * step 2.3: list element slots live in the array VALUES block (the scan unit),
 * not the ListObject. A black ListObject sharing a white array must still shade
 * on an in-capacity append (A2/C3, C2); a black array skips.
 */
static void test_list_append_scan_unit(void)
{
    setup();
    TValue *arr = gc_alloc_values(4);
    ListObject *list = new_list_view(arr, 0, 2, 4);
    Node *old = new_node();
    Node *old2 = new_node();
    Node *nw = new_node();
    Node *nw2 = new_node();
    arr[2] = obj_value(old);
    arr[3] = obj_value(old2);
    GC_COLOR_SET(GC_HEADER(list), GC_COLOR_BLACK); /* logical owner black */

    gc_switch(GC_CO_MARK);
    /* in-capacity append: blk is the white array, not the black ListObject */
    gc_wb_values_store(list->array, &list->array[list->end], obj_value(nw));
    list->end++;

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("list: append published", arr[2].obj == (Object *)nw);
    test_cond("list: white array shades despite black owner (A2/C3)", n == 1 && rec[0] == old);

    /* a black array is fully scanned: append skips shade */
    GC_COLOR_SET(GC_HEADER(arr), GC_COLOR_BLACK);
    gc_wb_values_store(list->array, &list->array[list->end], obj_value(nw2));
    list->end++;
    test_cond("list: black array skips shade", drain_records(rec, 8) == 0);
    teardown();
}

/* step 2.3: replacing list->array shades the old block unless the owner is black */
static void test_list_array_replace(void)
{
    setup();
    TValue *old_arr = gc_alloc_values(2);
    TValue *new_arr = gc_alloc_values(2);
    TValue *new_arr2 = gc_alloc_values(2);
    ListObject *white = new_list_view(old_arr, 0, 0, 2);
    ListObject *black = new_list_view(old_arr, 0, 0, 2);
    GC_COLOR_SET(GC_HEADER(black), GC_COLOR_BLACK);

    gc_switch(GC_CO_MARK);
    gc_wb_store_ptr(white, (void **)&white->array, new_arr);

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("list: white owner shades old array", n == 1 && rec[0] == old_arr);
    test_cond("list: new array published", white->array == new_arr);

    /* black owner already grayed its storage: no shade on replacement */
    gc_wb_store_ptr(black, (void **)&black->array, new_arr2);
    test_cond("list: black owner skips old-array shade", drain_records(rec, 8) == 0);
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Step 3: state machine + deterministic interleaving (A1/A2/C2)           |
 +---------------------------------------------------------------------------*/

/*
 * A1 (§3.3): cms keeps the scan unit gray while scanning and release-blackens
 * only after the children are marked. A black unit's overwrite needs no shade.
 */
static void test_a1_scan_blacken_after(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    TValue *host = gc_alloc_values(1);
    Node *child = new_node();
    Node *nw = new_node();
    host[0] = obj_value(child);

    gc_switch(GC_CO_MARK);
    gc_mark(host); /* white -> gray, queued */
    test_cond("a1: host gray before scan", GC_COLOR_GET(GC_HEADER(host)) == GC_COLOR_GRAY);
    gc_scan_one(host);
    test_cond("a1: host black only after scan", GC_COLOR_GET(GC_HEADER(host)) == GC_COLOR_BLACK);
    test_cond("a1: child marked by the scan", GC_COLOR_GET(GC_HEADER(child)) == GC_COLOR_GRAY);

    gc_wb_store(host, &host[0], obj_value(nw));
    void *rec[8];
    test_cond("a1: black unit overwrite skips shade", drain_records(rec, 8) == 0);
    teardown();
}

/* A1: a unit still gray (mid-scan) shades the old value of an overwritten slot */
static void test_a1_gray_shades_midscan(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    TValue *host = gc_alloc_values(1);
    Node *old = new_node();
    Node *nw = new_node();
    host[0] = obj_value(old);

    gc_switch(GC_CO_MARK);
    GC_COLOR_SET(GC_HEADER(host), GC_COLOR_GRAY); /* being scanned, not yet black */
    gc_wb_store(host, &host[0], obj_value(nw));

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("a1: gray unit shades old mid-scan", n == 1 && rec[0] == old);
    teardown();
}

/*
 * C2 (§3.1): two slice views share one array. An in-capacity append on one view
 * overwrites a slot of the shared array; the S barrier shades the old value even
 * though both ListObject owners are black (the scan unit is the white array).
 */
static void test_c2_shared_view_append(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    TValue *arr = gc_alloc_values(4);
    ListObject *v1 = new_list_view(arr, 0, 2, 4);
    ListObject *v2 = new_list_view(arr, 0, 2, 4); /* alias shares arr */
    Node *old = new_node();
    Node *nw = new_node();
    arr[2] = obj_value(old);
    GC_COLOR_SET(GC_HEADER(v1), GC_COLOR_BLACK);
    GC_COLOR_SET(GC_HEADER(v2), GC_COLOR_BLACK);

    gc_switch(GC_CO_MARK);
    gc_wb_values_store(v1->array, &v1->array[v1->end], obj_value(nw));
    v1->end++;

    void *rec[8];
    int n = drain_records(rec, 8);
    test_cond("c2: shared array append shades old despite black views", n == 1 && rec[0] == old);
    test_cond("c2: append published in the shared array", arr[2].obj == (Object *)nw);
    teardown();
}

/* CO_MARK drains the gray deque to a fixpoint (no records, no frozen stacks) */
static void test_co_mark_drains(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_epoch = 1;
    Node *a = new_node();
    Node *b = new_node();
    a->ref = (Object *)b;

    gc_switch(GC_CO_MARK);
    gc_mark(a);
    gc_co_mark();

    test_cond("co_mark: a scanned black", GC_COLOR_GET(GC_HEADER(a)) == GC_COLOR_BLACK);
    test_cond("co_mark: child b scanned black", GC_COLOR_GET(GC_HEADER(b)) == GC_COLOR_BLACK);
    test_cond("co_mark: gray deque drained", wsdq_size(&gc.gray_dq) == 0);
    teardown();
}

/*
 * Remark (§6) consumes a P's partial buffer in place, marks + scans the records
 * to a fixpoint, and advances the cycle. The old ref and its child survive.
 */
static void test_remark_consumes_records(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.cycle = 0;
    gc.snap_epoch = 1;
    TValue *host = gc_alloc_values(1);
    Node *old = new_node();
    Node *child = new_node();
    old->ref = (Object *)child;
    host[0] = obj_value(old);

    gc_switch(GC_CO_MARK);
    gc_wb_store(host, &host[0], nil_value); /* shade old into the partial buffer */

    gc_switch(GC_REMARK);
    gc_flush_mcaches(); /* STW-2 precondition for the Remark VERIFY audit */
    gc_remark();

    test_cond("remark: old ref scanned black", GC_COLOR_GET(GC_HEADER(old)) == GC_COLOR_BLACK);
    test_cond("remark: child of old scanned black", GC_COLOR_GET(GC_HEADER(child)) == GC_COLOR_BLACK);
    test_cond("remark: cycle advanced", gc.cycle == 1);
    test_cond("remark: partial buffer consumed", kl_p_current()->wb->n == 0);
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Concurrent take-away sweep (§7.1, step 4.2)                             |
 +---------------------------------------------------------------------------*/

/*
 * A lagging span on the partial list is detached, swept exclusively and
 * returned: the white garbage slot is freed, the black survivor flips white
 * with age++, the span carries the new stamp and sits on the partial list.
 */
static void test_co_sweep_takeaway(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    Node *live = new_node();
    Node *dead = new_node();
    GC_COLOR_SET(GC_HEADER(live), GC_COLOR_BLACK);
    GCSpan *s = gc_span_of(live);
    size_t slot = s->slot_size;

    /* Remark end: mcache flushed (settles used), cycle advanced, counters zeroed */
    gc_flush_mcaches();
    size_t used = CNT_GET(gc.used_size);
    gc.cycle++;
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));

    gc_switch(GC_CO_SWEEP);
    gc_co_sweep();

    test_cond("co_sweep: white garbage freed", GC_COLOR_GET(GC_HEADER(dead)) == 0);
    test_cond("co_sweep: black survivor flipped white",
              GC_COLOR_GET(GC_HEADER(live)) == GC_COLOR_WHITE);
    test_cond("co_sweep: survivor aged", GC_HEADER(live)->age == 1);
    test_cond("co_sweep: span stamped and returned", s->sweep_epoch == gc.cycle && s->owner == -1);
    test_cond("co_sweep: span back on partial",
              list_first(&gc.spans.central[s->sizeclass].partial, GCSpan, link) == s);
    test_cond("co_sweep: used dropped by one slot", CNT_GET(gc.used_size) == used - slot);
    test_cond("co_sweep: survivor counted", CNT_GET(gc.nr_normal) == 1);
    test_cond("co_sweep: stats freed 1 alive 1",
              gc.stats.last.freed == 1 && gc.stats.last.alive == 1);
    teardown();
}

/*
 * A full span of black survivors: the sweeper visits the full list too (G6),
 * flips every slot white and returns the span to the full list (nfree == 0).
 * A second sweep finds nothing lagging and changes no stats.
 */
static void test_co_sweep_full_list(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    int sc = 0;
    GCSpan *s = gc_span_get(&gc.spans, sc, 0, gc.cycle);
    for (uint16_t i = 0; i < s->nslots; i++) {
        GCHeader *hdr = gc_span_alloc_slot(s);
        hdr->size = gc_class_payload(sc);
        hdr->kind = GC_KIND_BYTES; /* no _free walk at fini */
        hdr->flags = GC_F_SMALL;
        GC_COLOR_SET(hdr, GC_COLOR_BLACK);
    }
    gc_span_put(&gc.spans, s);
    test_cond("co_sweep full: span on the full list",
              list_first(&gc.spans.central[sc].full, GCSpan, link) == s);

    gc.cycle++;
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_switch(GC_CO_SWEEP);
    gc_co_sweep();

    int ok = 1;
    for (uint16_t i = 0; i < s->nslots; i++) {
        GCHeader *hdr = (GCHeader *)(s->base + (size_t)i * s->slot_size);
        if (GC_COLOR_GET(hdr) != GC_COLOR_WHITE) ok = 0;
        if (hdr->age != 1) ok = 0;
    }
    test_cond("co_sweep full: every slot flipped white and aged", ok);
    test_cond("co_sweep full: span stays full, stamped",
              s->nfree == 0 && s->sweep_epoch == gc.cycle &&
              list_first(&gc.spans.central[sc].full, GCSpan, link) == s);
    test_cond("co_sweep full: survivors counted", CNT_GET(gc.nr_normal) == s->nslots);

    size_t alive = gc.stats.last.alive;
    gc_co_sweep();
    test_cond("co_sweep full: swept span not revisited", gc.stats.last.alive == alive);
    teardown();
}

/*
 * Review R-C (one-shot detach): a class with lagging partial spans, a lagging
 * full span and a current-stamped partial span sweeps every lagging span of
 * both lists in one pass; the stamped span keeps its newborn white slot (a
 * revisit would free it). A second pass changes no stats.
 */
static void test_co_sweep_mixed_lists(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    int sc = 0;
    uint32_t payload = gc_class_payload(sc);

    /*
     * take all four spans before returning any: gc_span_get hands out the
     * first partial, so an early put would recycle the span just returned
     */
    GCSpan *p1 = gc_span_get(&gc.spans, sc, 0, gc.cycle);
    GCSpan *p2 = gc_span_get(&gc.spans, sc, 0, gc.cycle);
    GCSpan *f1 = gc_span_get(&gc.spans, sc, 0, gc.cycle);
    GCSpan *p3 = gc_span_get(&gc.spans, sc, 0, gc.cycle);
    size_t slot = p1->slot_size;

    /* lagging partial: one black survivor + one white garbage */
    GCHeader *live = gc_span_alloc_slot(p1);
    live->size = payload;
    live->kind = GC_KIND_BYTES;
    live->flags = GC_F_SMALL;
    GC_COLOR_SET(live, GC_COLOR_BLACK);
    GCHeader *dead1 = gc_span_alloc_slot(p1);
    dead1->size = payload;
    dead1->kind = GC_KIND_BYTES;
    dead1->flags = GC_F_SMALL;
    GC_COLOR_SET(dead1, GC_COLOR_WHITE);

    /* lagging partial: all garbage, becomes empty after the sweep */
    GCHeader *dead2 = gc_span_alloc_slot(p2);
    dead2->size = payload;
    dead2->kind = GC_KIND_BYTES;
    dead2->flags = GC_F_SMALL;
    GC_COLOR_SET(dead2, GC_COLOR_WHITE);

    /* lagging full span of black survivors */
    for (uint16_t i = 0; i < f1->nslots; i++) {
        GCHeader *hdr = gc_span_alloc_slot(f1);
        hdr->size = payload;
        hdr->kind = GC_KIND_BYTES;
        hdr->flags = GC_F_SMALL;
        GC_COLOR_SET(hdr, GC_COLOR_BLACK);
    }

    /* partial with a newborn white slot: must stay untouched */
    GCHeader *born = gc_span_alloc_slot(p3);
    born->size = payload;
    born->kind = GC_KIND_BYTES;
    born->flags = GC_F_SMALL;
    GC_COLOR_SET(born, GC_COLOR_WHITE);

    gc.cycle++;
    /* p3 mimics a sweep-on-take span: stamped with the new cycle */
    p3->sweep_epoch = gc.cycle;
    gc_span_put(&gc.spans, p1);
    gc_span_put(&gc.spans, p2);
    gc_span_put(&gc.spans, f1);
    gc_span_put(&gc.spans, p3);

    /* the manual slot allocations above bypassed the used_size accounting */
    CNT_SET(gc.used_size, (4 + (size_t)f1->nslots) * slot);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));

    gc_switch(GC_CO_SWEEP);
    gc_co_sweep();

    test_cond("co_sweep mixed: garbage of both partials freed",
              GC_COLOR_GET(dead1) == 0 && GC_COLOR_GET(dead2) == 0);
    test_cond("co_sweep mixed: survivor flipped white",
              GC_COLOR_GET(live) == GC_COLOR_WHITE && live->age == 1);
    test_cond("co_sweep mixed: all-garbage span emptied",
              p2->nfree == p2->nslots && p2->owner == -1 && p2->sweep_epoch == gc.cycle);
    int ok = 1;
    for (uint16_t i = 0; i < f1->nslots; i++) {
        GCHeader *hdr = (GCHeader *)(f1->base + (size_t)i * f1->slot_size);
        if (GC_COLOR_GET(hdr) != GC_COLOR_WHITE) ok = 0;
    }
    test_cond("co_sweep mixed: full span swept and stamped",
              ok && f1->nfree == 0 && f1->sweep_epoch == gc.cycle &&
              list_first(&gc.spans.central[sc].full, GCSpan, link) == f1);
    test_cond("co_sweep mixed: stamped span keeps its newborn",
              GC_COLOR_GET(born) == GC_COLOR_WHITE && p3->nfree == p3->nslots - 1);
    test_cond("co_sweep mixed: stats cover both lists",
              gc.stats.last.freed == 2 && gc.stats.last.alive == 1 + (size_t)f1->nslots);
    test_cond("co_sweep mixed: survivors counted",
              CNT_GET(gc.nr_normal) == 1 + (size_t)f1->nslots);
    test_cond("co_sweep mixed: used dropped by two slots",
              CNT_GET(gc.used_size) == (2 + (size_t)f1->nslots) * slot);

    size_t alive = gc.stats.last.alive;
    size_t freed = gc.stats.last.freed;
    gc_co_sweep();
    test_cond("co_sweep mixed: second pass revisits nothing",
              gc.stats.last.alive == alive && gc.stats.last.freed == freed);
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Sweep-on-take + G2 reentry guard (§7.1, step 4.3)                       |
 +---------------------------------------------------------------------------*/

/*
 * The mutator's slow path takes a lagging partial span and sweeps it itself
 * (P-exclusive, outside every lock): garbage freed, survivor flipped white,
 * span stamped and installed as cur[sc]; a new allocation lands in it white.
 * Re-taking the swept span in the same cycle must not sweep it again.
 */
static void test_sweep_on_take(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    Node *live = new_node();
    Node *dead = new_node();
    GC_COLOR_SET(GC_HEADER(live), GC_COLOR_BLACK);
    GCSpan *s = gc_span_of(live);
    size_t slot = s->slot_size;
    int sc = s->sizeclass;

    /* Remark end: mcache flushed, cycle advanced, counters zeroed */
    gc_flush_mcaches();
    size_t used = CNT_GET(gc.used_size);
    gc.cycle++;
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_switch(GC_CO_SWEEP);

    Processor *p = kl_p_current();
    GCSpan *t = gc_refill(p, sc);
    test_cond("sweep-on-take: lagging span taken, not skipped", t == s);
    test_cond("sweep-on-take: cur installed, owner is the P",
              p->mc.cur[sc] == s && s->owner == p->id);
    test_cond("sweep-on-take: white garbage freed", GC_COLOR_GET(GC_HEADER(dead)) == 0);
    test_cond("sweep-on-take: black survivor flipped white, aged",
              GC_COLOR_GET(GC_HEADER(live)) == GC_COLOR_WHITE && GC_HEADER(live)->age == 1);
    test_cond("sweep-on-take: span stamped with the cycle", s->sweep_epoch == gc.cycle);
    test_cond("sweep-on-take: used dropped, survivor counted",
              CNT_GET(gc.used_size) == used - slot && CNT_GET(gc.nr_normal) == 1);
    test_cond("sweep-on-take: stats freed 1 alive 1",
              gc.stats.last.freed == 1 && gc.stats.last.alive == 1);

    /* a new allocation lands in the swept span, white (§7.2) */
    Node *fresh = new_node();
    test_cond("sweep-on-take: new object white in the swept span",
              gc_span_of(fresh) == s && GC_COLOR_GET(GC_HEADER(fresh)) == GC_COLOR_WHITE);

    /* hand the span back and re-take it: stamped, so no second sweep */
    size_t alive = gc.stats.last.alive;
    GCSpan *u = gc_refill(p, sc);
    test_cond("sweep-on-take: swept span not swept again",
              u == s && gc.stats.last.alive == alive);
    teardown();
}

/*
 * G2 (§7.1): a _free hook that breaks the contract and allocates re-enters
 * gc_refill, which installs its own cur[sc]. The outer take must not
 * overwrite it: the swept outer span goes back to the central list, the
 * inner one stays. The hook allocates via the internal gc_alloc_small so the
 * debug assert at the public gc_alloc_block entry does not fire: this test
 * exercises the release-mode graceful handling of the violation.
 */
static int g2_hook_ran;
static GCSpan *g2_inner_span;

static void g2_free_hook(Object *self)
{
    (void)self;
    g2_hook_ran = 1;

    /* violating allocation: re-enters gc_refill and installs cur[sc] */
    Processor *p = kl_p_current();
    int sc = gc_size_class(sizeof(Node));
    Node *n = gc_alloc_small(p, sc, sizeof(Node), GC_KIND_OBJECT);
    INIT_OBJECT_HEAD(n, &node_type, 0);
    g2_inner_span = p->mc.cur[sc];
}

static TypeObject g2_type = { .name = "G2", ._free = g2_free_hook };

static void test_sweep_on_take_g2(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    Node *live = new_node();
    Node *dead = gc_alloc(sizeof(Node));
    INIT_OBJECT_HEAD(dead, &g2_type, 0);
    GC_COLOR_SET(GC_HEADER(live), GC_COLOR_BLACK);
    GCSpan *s = gc_span_of(live);
    int sc = s->sizeclass;

    gc_flush_mcaches();
    gc.cycle++;
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_switch(GC_CO_SWEEP);

    g2_hook_ran = 0;
    g2_inner_span = NULL;
    Processor *p = kl_p_current();
    GCSpan *t = gc_refill(p, sc);

    test_cond("g2: hook ran during sweep-on-take", g2_hook_ran);
    test_cond("g2: inner cur kept, not overwritten",
              t == g2_inner_span && p->mc.cur[sc] == t);
    test_cond("g2: outer span returned, not leaked",
              t != s && s->owner == -1 && s->sweep_epoch == gc.cycle &&
              list_first(&gc.spans.central[sc].partial, GCSpan, link) == s);
    test_cond("g2: outer span swept before return",
              GC_COLOR_GET(GC_HEADER(dead)) == 0 &&
              GC_COLOR_GET(GC_HEADER(live)) == GC_COLOR_WHITE);
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Concurrent large-block sweep (§7.3, step 4.4)                           |
 +---------------------------------------------------------------------------*/

static int large_on_free_ran;

static void large_on_free(void *ptr, int kind, size_t size)
{
    (void)ptr;
    (void)kind;
    (void)size;
    large_on_free_ran++;
}

/*
 * The gc.lock batch sweep frees lagging white garbage (hook outside the
 * lock), flips/stamps the black survivor and skips the current-stamped
 * CO_SWEEP birth — epoch before color (R3). A second pass finds every block
 * stamped and changes nothing.
 */
static void test_co_sweep_large(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc_alloc_bytes(GC_SMALL_MAX + 1); /* white garbage, lagging after cycle++ */
    void *live = gc_alloc_bytes(GC_SMALL_MAX + 1);
    GC_COLOR_SET(GC_HEADER(live), GC_COLOR_BLACK);
    GCLarge *live_lg = GC_LARGE(GC_HEADER(live));
    size_t total = sizeof(GCLarge) + GC_SMALL_MAX + 1;

    /*
     * gh-155: births link on the P's private birth list; the STW flush merges
     * them into large_list before the sweep, exactly as STW-2 does at runtime.
     */
    gc_flush_mcaches();

    /* Remark end: cycle advanced, counters zeroed */
    gc.cycle++;
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_switch(GC_CO_SWEEP);

    /*
     * A CO_SWEEP birth stays on the birth list (white, current-stamped): the
     * sweep never sees it this cycle; it merges at the next STW flush.
     */
    void *fresh = gc_alloc_bytes(GC_SMALL_MAX + 1);
    GCLarge *fresh_lg = GC_LARGE(GC_HEADER(fresh));
    size_t used = CNT_GET(gc.used_size);

    gc.hooks.on_free = large_on_free;
    large_on_free_ran = 0;
    gc_co_sweep_large();
    gc.hooks.on_free = NULL;

    test_cond("co_sweep large: garbage unlinked, hook ran",
              large_on_free_ran == 1 && list_first(&gc.large_list, GCLarge, link) == live_lg);
    test_cond("co_sweep large: black survivor flipped white, aged",
              GC_COLOR_GET(GC_HEADER(live)) == GC_COLOR_WHITE && GC_HEADER(live)->age == 1);
    test_cond("co_sweep large: survivor stamped", live_lg->sweep_epoch == gc.cycle);
    test_cond("co_sweep large: current-stamped birth untouched on the birth list",
              GC_COLOR_GET(GC_HEADER(fresh)) == GC_COLOR_WHITE && GC_HEADER(fresh)->age == 0 &&
              fresh_lg->sweep_epoch == gc.cycle &&
              list_next(live_lg, link, &gc.large_list) == NULL &&
              list_first(&kl_p_current()->mc.large_births, GCLarge, link) == fresh_lg);
    test_cond("co_sweep large: used dropped by one block", CNT_GET(gc.used_size) == used - total);
    test_cond("co_sweep large: survivor counted, birth not", CNT_GET(gc.nr_normal) == 1);
    test_cond("co_sweep large: stats freed 1 alive 1",
              gc.stats.last.freed == 1 && gc.stats.last.freed_size == total &&
              gc.stats.last.alive == 1 && gc.stats.last.alive_size == total);

    /* every block now carries the current stamp: a second pass changes nothing */
    gc_co_sweep_large();
    test_cond("co_sweep large: swept blocks not revisited",
              gc.stats.last.freed == 1 && gc.stats.last.alive == 1);

    /* the next STW flush merges the birth; the current stamp still skips it */
    gc_flush_mcaches();
    gc_co_sweep_large();
    test_cond("co_sweep large: merged birth skipped, survivor intact",
              gc.stats.last.freed == 1 && gc.stats.last.alive == 1 &&
              list_next(live_lg, link, &gc.large_list) == fresh_lg &&
              GC_COLOR_GET(GC_HEADER(fresh)) == GC_COLOR_WHITE && GC_HEADER(fresh)->age == 0);
    teardown();
}

/*
 * More garbage than one batch (GC_LARGE_BATCH): the cursor crosses the
 * unlocked free window and survivor nodes, and the head-to-tail pass frees
 * every garbage block exactly once, leaving only the stamped survivors.
 */
static void test_co_sweep_large_batch(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    size_t total = sizeof(GCLarge) + GC_SMALL_MAX + 1;
    GCLarge *live[3];
    int ndead = 0;

    /* 8 garbage, survivor, 8 garbage, survivor, 4 garbage, survivor */
    for (int round = 0; round < 3; round++) {
        int n = 8;
        if (round == 2) n = 4;
        for (int i = 0; i < n; i++) {
            gc_alloc_bytes(GC_SMALL_MAX + 1); /* white garbage */
            ndead++;
        }
        void *p = gc_alloc_bytes(GC_SMALL_MAX + 1);
        GC_COLOR_SET(GC_HEADER(p), GC_COLOR_BLACK);
        live[round] = GC_LARGE(GC_HEADER(p));
    }

    /* gh-155: merge the births into large_list before the sweep (STW-2 flush) */
    gc_flush_mcaches();

    gc.cycle++;
    CNT_SET(gc.count, 0);
    CNT_SET(gc.nr_normal, 0);
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    size_t used = CNT_GET(gc.used_size);
    gc_switch(GC_CO_SWEEP);
    gc_co_sweep_large();

    /* only the three survivors remain, in order, flipped and stamped */
    int ok = 1, n = 0;
    GCLarge *lg;
    list_foreach(lg, link, &gc.large_list) {
        if (n >= 3 || lg != live[n]) ok = 0;
        if (GC_COLOR_GET(&lg->hdr) != GC_COLOR_WHITE) ok = 0;
        if (lg->hdr.age != 1) ok = 0;
        if (lg->sweep_epoch != gc.cycle) ok = 0;
        n++;
    }
    test_cond("co_sweep large batch: only survivors remain, in order", ok && n == 3);
    test_cond("co_sweep large batch: all garbage freed across batches",
              gc.stats.last.freed == (size_t)ndead &&
              gc.stats.last.freed_size == (size_t)ndead * total);
    test_cond("co_sweep large batch: survivors counted",
              CNT_GET(gc.nr_normal) == 3 && gc.stats.last.alive == 3);
    test_cond("co_sweep large batch: used dropped by the garbage",
              CNT_GET(gc.used_size) == used - (size_t)ndead * total);
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Full fallback & G4 pressure signal (§9.1/§7.4, step 4.5)                 |
 +---------------------------------------------------------------------------*/

/* a perm root whose _mark keeps a normal object reachable across a fallback */
typedef struct _Root {
    OBJECT_HEAD
    Object *ref;
} Root;

static void root_mark(Object *self) { gc_mark(((Root *)self)->ref); }
static TypeObject root_type = { .name = "Root", ._mark = root_mark };

static Root *new_root(Object *ref)
{
    Root *r = gc_alloc_perm_obj(r, 1);
    INIT_OBJECT_HEAD(r, &root_type, 0);
    r->ref = ref;
    return r;
}

/*
 * force_full at STW-2 (§9.1): discard every barrier record and the gray deque,
 * reset normal blocks to white, then re-mark from roots and sweep the whole
 * graph. The rooted survivor (and its child) stay, the unrooted garbage and the
 * barrier host are freed, counters are zeroed in the stopped region and the
 * force_full signal is cleared.
 */
static void test_fallback_full(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.cycle = 0;

    Node *survivor = new_node();
    Node *child = new_node();
    Node *garbage = new_node();
    survivor->ref = (Object *)child;
    TValue *host = gc_alloc_values(1);
    host[0] = obj_value(garbage);
    Root *root = new_root((Object *)survivor); /* perm root keeps survivor */

    /* a pending barrier record (partial -> filled) the fallback must discard */
    gc_switch(GC_CO_MARK);
    gc_wb_store(host, &host[0], nil_value);
    gc_wb_flush(&kl_p_current()->wb);
    test_cond("fallback: record pending before fallback", gc_wb_filled_count() == 1);

    gc_wb_force_full();
    gc_switch(GC_REMARK);
    /* STW-2 order: flush cur[] back to central before the fallback sweeps */
    gc_flush_mcaches();
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));
    gc_cms_fallback_full();

    test_cond("fallback: filled queue discarded", gc_wb_filled_count() == 0);
    test_cond("fallback: partial buffer cleared", kl_p_current()->wb->n == 0);
    test_cond("fallback: gray deque discarded", wsdq_size(&gc.gray_dq) == 0);
    test_cond("fallback: force_full reset", gc_wb_force_full_get() == 0);
    test_cond("fallback: cycle advanced", gc.cycle == 1);
    test_cond("fallback: survivor re-marked then swept white",
              GC_COLOR_GET(GC_HEADER(survivor)) == GC_COLOR_WHITE);
    test_cond("fallback: child of survivor kept",
              GC_COLOR_GET(GC_HEADER(child)) == GC_COLOR_WHITE);
    test_cond("fallback: unrooted garbage freed", GC_COLOR_GET(GC_HEADER(garbage)) == 0);
    test_cond("fallback: barrier host freed", GC_COLOR_GET(GC_HEADER(host)) == 0);
    test_cond("fallback: perm root untouched",
              GC_COLOR_GET(GC_HEADER(root)) == GC_COLOR_WHITE && GC_HEADER(root)->age == 255);
    test_cond("fallback: survivors counted, new count zeroed",
              CNT_GET(gc.nr_normal) == 2 && CNT_GET(gc.count) == 0);
    test_cond("fallback: stats freed garbage + host", gc.stats.last.freed == 2);
    teardown();
}

/*
 * G4 (§7.4): force_full is reset only at Remark/fallback, both before CO_SWEEP.
 * A pressure signal raised during CO_SWEEP must survive the cycle tail
 * (post_collect + DONE) and be observed by the next Remark, which falls back.
 */
static void test_g4_force_full_persists(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.cycle = 0;
    memset(&gc.stats.last, 0, sizeof(gc.stats.last));

    /* Remark clears any pending signal at the end (CO_SWEEP starts clean) */
    gc_switch(GC_REMARK);
    gc_wb_force_full();
    gc_flush_mcaches(); /* STW-2 precondition for the Remark VERIFY audit */
    gc_remark();
    test_cond("g4: remark clears force_full", gc_wb_force_full_get() == 0);

    /* a mutator hits the valve during CO_SWEEP */
    gc_switch(GC_CO_SWEEP);
    gc_wb_force_full();
    test_cond("g4: CO_SWEEP pressure sets force_full", gc_wb_force_full_get() == 1);

    /* the cycle tail must not clear it (no reset in post_collect/DONE) */
    gc_post_collect(gc_now_ms(), 0, 0, 0);
    gc_switch(GC_DONE);
    test_cond("g4: force_full survives the CO_SWEEP tail", gc_wb_force_full_get() == 1);

    /* the next cycle's Remark observes it (and would fall back) */
    gc_switch(GC_REMARK);
    test_cond("g4: next Remark observes force_full", gc_wb_force_full_get() == 1);
    gc_wb_force_full_reset();
    teardown();
}

/*
 * 5.0 stats: a full cms cycle reports both pause times and no fallback; a
 * force_full cycle counts as a pressure fallback, a buffer-exhaustion cycle
 * as a buffer fallback. The sole mutator is simulated stopped at a safepoint
 * so both stop handshakes complete without a real M.
 */
static void test_stats_pauses_fallbacks(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.cycle = 0;

    Node *survivor = new_node();
    new_root((Object *)survivor); /* perm root keeps it across every cycle */
    new_node();                   /* unrooted garbage, freed by cycle 1 */

    /* the one mutator stands stopped at a safepoint for all three cycles */
    kl_enter_safepoint();

    /* cycle 1: normal concurrent cycle, no fallback */
    size_t freed = gc_cms_collect();
    test_cond("stats: normal cycle frees the unrooted node", freed == 1);
    test_cond("stats: normal cycle has no fallback cause", gc.stats.last.fallback == 0);
    test_cond("stats: both pauses timed",
              gc.stats.last.stw1_ms > 0 && gc.stats.last.stw2_ms > 0);
    test_cond("stats: pauses within the cycle elapsed",
              gc.stats.last.stw1_ms + gc.stats.last.stw2_ms <= gc.stats.last.elapsed_ms);
    test_cond("stats: no fallback counted",
              gc.stats.pressure_fallbacks == 0 && gc.stats.buffer_fallbacks == 0);
    double sum1 = gc.stats.last.stw1_ms;
    double sum2 = gc.stats.last.stw2_ms;
    test_cond("stats: cumulative pauses after one cycle",
              gc.stats.stw1_ms == sum1 && gc.stats.stw2_ms == sum2);

    /* cycle 2: pressure fallback (force_full raised before the cycle) */
    gc_wb_force_full();
    gc_cms_collect();
    test_cond("stats: pressure fallback classified", gc.stats.last.fallback == 1);
    test_cond("stats: pressure counted once",
              gc.stats.pressure_fallbacks == 1 && gc.stats.buffer_fallbacks == 0);
    test_cond("stats: fallback pause covers the full sweep",
              gc.stats.last.stw2_ms >= gc.stats.last.sweep_ms);
    sum1 += gc.stats.last.stw1_ms;
    sum2 += gc.stats.last.stw2_ms;
    test_cond("stats: cumulative pauses track both cycles",
              gc.stats.stw1_ms == sum1 && gc.stats.stw2_ms == sum2);

    /* cycle 3: buffer exhaustion fallback (fault injection, pool empty) */
    gc_wb_set_fault(1);
    gc_wb_push(&kl_p_current()->wb, survivor);
    gc_wb_set_fault(0);
    test_cond("stats: exhaustion raises force_full + buffer fault",
              gc_wb_force_full_get() == 1 && gc_wb_buffer_fault_get() == 1);
    gc_cms_collect();
    test_cond("stats: buffer fallback classified", gc.stats.last.fallback == 2);
    test_cond("stats: buffer counted once, pressure unchanged",
              gc.stats.buffer_fallbacks == 1 && gc.stats.pressure_fallbacks == 1);
    test_cond("stats: fallback teardown clears both flags",
              gc_wb_force_full_get() == 0 && gc_wb_buffer_fault_get() == 0);
    test_cond("stats: survivor kept across all cycles",
              GC_COLOR_GET(GC_HEADER(survivor)) == GC_COLOR_WHITE);

    leave_safepoint();
    teardown();
}

#ifndef NDEBUG
/*---------------------------------------------------------------------------+
 |   VERIFY (§11.1, step 5.1a): debug/asan only, release compiles it out     |
 +---------------------------------------------------------------------------*/

/* fork-death helper (as test_gc.c): the child audits the inherited heap */
static int verify_child_aborts(void)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        gc_verify_marked();
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/*
 * E3 positive: a fully marked rooted graph passes; perm/old-age referents
 * (A3: never colored) and unrooted floating garbage are skipped, and the
 * pass mutates no color.
 */
static void test_verify_e3_pass(void)
{
    setup();
    gc.mode = GC_MODE_CMS;

    Node *child = new_node();
    Node *host = new_node();
    host->ref = (Object *)child;
    new_root((Object *)host);

    /* A3: an age>=threshold referent is never colored, must not be flagged */
    Node *old = new_node();
    GC_HEADER(old)->age = gc.age_threshold;
    Node *host2 = new_node();
    host2->ref = (Object *)old;
    new_root((Object *)host2);

    Node *garbage = new_node(); /* unrooted, white: floating garbage is legal */

    gc_switch(GC_REMARK);
    gc_mark_roots();
    gc_scan();
    gc_flush_mcaches(); /* STW-2 precondition: cur[] spans back to central */
    gc_verify_marked(); /* must not panic */

    test_cond("verify: rooted graph passes, deque stays empty",
              wsdq_size(&gc.gray_dq) == 0);
    test_cond("verify: check only, no color mutation",
              GC_COLOR_GET(GC_HEADER(child)) == GC_COLOR_BLACK &&
              GC_COLOR_GET(GC_HEADER(old)) == GC_COLOR_WHITE &&
              GC_COLOR_GET(GC_HEADER(garbage)) == GC_COLOR_WHITE);
    teardown();
}

/* E3③: a black block with a white child = a missed barrier mark, must panic */
static void test_verify_e3_missed_mark(void)
{
    setup();
    gc.mode = GC_MODE_CMS;

    Node *child = new_node();
    Node *host = new_node();
    host->ref = (Object *)child;
    new_root((Object *)host);

    gc_switch(GC_REMARK);
    /* blacken host without scanning: the child stays white (missed mark) */
    GC_COLOR_SET(GC_HEADER(host), GC_COLOR_BLACK);
    gc_flush_mcaches(); /* STW-2 precondition: the walk must see these spans */
    test_cond("verify: black parent with white child panics", verify_child_aborts());
    teardown();
}

/* E3②: the Remark fixpoint must leave the gray deque empty */
static void test_verify_e3_gray_deque(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    Node *n = new_node();
    gc_switch(GC_REMARK);
    gc_mark(n); /* gray + queued: a fixpoint would have drained it */
    test_cond("verify: gray deque at fixpoint panics", verify_child_aborts());
    teardown();
}

/* E3②: a gray block outside the deque is a broken invariant too */
static void test_verify_e3_stray_gray(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    Node *n = new_node();
    gc_switch(GC_REMARK);
    GC_COLOR_SET(GC_HEADER(n), GC_COLOR_GRAY); /* gray, never queued */
    gc_flush_mcaches(); /* STW-2 precondition: the walk must see this span */
    test_cond("verify: stray gray block panics", verify_child_aborts());
    teardown();
}

/*
 * VERIFY runs inside every debug cms cycle: a normal cycle audits at the
 * Remark fixpoint, a fallback cycle audits the full re-mark (§9.1 step 4).
 * A rooted parent->child graph exercises the black-children check end to end.
 */
static void test_verify_full_cycle(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.cycle = 0;

    Node *child = new_node();
    Node *survivor = new_node();
    survivor->ref = (Object *)child;
    new_root((Object *)survivor);
    new_node(); /* unrooted garbage */

    kl_enter_safepoint();
    gc_cms_collect(); /* normal: VERIFY at the Remark fixpoint */
    test_cond("verify: normal cycle audits clean",
              gc.cycle == 1 && gc.stats.last.fallback == 0);
    gc_wb_force_full();
    gc_cms_collect(); /* fallback: VERIFY the re-mark before the sweep */
    test_cond("verify: fallback cycle audits clean",
              gc.cycle == 2 && gc.stats.last.fallback == 1);
    leave_safepoint();
    teardown();
}

/*---------------------------------------------------------------------------+
 |   Snapshot bitmap (§11.3, step 5.1b): opt-in until step 6 (decision B)    |
 +---------------------------------------------------------------------------*/

/* fork-death helper (as verify_child_aborts): the child audits the bitmap */
static int snapshot_child_aborts(void)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        freopen("/dev/null", "w", stdout);
        freopen("/dev/null", "w", stderr);
        gc_snapshot_check();
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/* membership probe: a stack key with the same hash/equal as the nodes */
static int snap_member(void *ptr)
{
    GCSnapNode key;
    hashmap_entry_init(&key.entry, mem_hash(&ptr, sizeof(ptr)));
    key.ptr = ptr;
    return hashmap_get(&gc.snap_map, &key.entry) != NULL;
}

/*
 * Positive: the build records the rooted graph without coloring or queueing;
 * after a full mark every member is non-white and the audit passes. Old-age
 * referents (A3: never colored) and unrooted garbage stay out of the bitmap.
 */
static void test_snapshot_pass(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_enabled = 1;

    Node *child = new_node();
    Node *host = new_node();
    host->ref = (Object *)child;
    new_root((Object *)host);

    /* A3: an age>=threshold referent is never colored, never a member */
    Node *old = new_node();
    GC_HEADER(old)->age = gc.age_threshold;
    Node *host2 = new_node();
    host2->ref = (Object *)old;
    new_root((Object *)host2);

    Node *garbage = new_node(); /* unrooted: never a bitmap member */

    gc_flush_mcaches(); /* the build must see every span, as at STW-1 */
    gc_switch(GC_MARK_ROOTS);
    gc_snapshot_build();

    test_cond("snapshot: build colors nothing and queues nothing",
              GC_COLOR_GET(GC_HEADER(child)) == GC_COLOR_WHITE &&
              GC_COLOR_GET(GC_HEADER(host)) == GC_COLOR_WHITE &&
              wsdq_size(&gc.gray_dq) == 0);
    test_cond("snapshot: rooted members recorded, old/garbage excluded",
              hashmap_size(&gc.snap_map) >= 3 &&
              snap_member(child) && snap_member(host) && snap_member(host2) &&
              !snap_member(old) && !snap_member(garbage));

    gc_switch(GC_REMARK);
    gc_mark_roots();
    gc_scan();
    gc_snapshot_check(); /* must not panic */
    test_cond("snapshot: audit passes and drops the bitmap", !gc.snap_active);
    teardown();
}

/*
 * Fault injection: a snapshot-reachable block left white — exactly what a
 * missed barrier would produce — must panic at the audit, proving the check
 * itself works (§11.3). Even floating garbage is caught: the block was
 * reachable at STW-1, so this cycle owes it a mark
 */
static void test_snapshot_missed_mark(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_enabled = 1;

    Node *child = new_node();
    Node *host = new_node();
    host->ref = (Object *)child;
    new_root((Object *)host);

    gc_flush_mcaches();
    gc_switch(GC_MARK_ROOTS);
    gc_snapshot_build();

    gc_switch(GC_REMARK);
    gc_mark_roots();
    gc_scan();
    /* simulate the missed barrier: child was snapshot-reachable, now white */
    GC_COLOR_SET(GC_HEADER(child), GC_COLOR_WHITE);
    test_cond("snapshot: snapshot-reachable but unmarked panics",
              snapshot_child_aborts());
    teardown();
}

/*
 * End to end: a normal cms cycle builds at STW-1 and audits at the Remark
 * fixpoint; a fallback cycle discards the bitmap without auditing (the
 * re-mark whites everything and starts from current roots)
 */
static void test_snapshot_full_cycle(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_enabled = 1;
    gc.cycle = 0;

    Node *child = new_node();
    Node *survivor = new_node();
    survivor->ref = (Object *)child;
    new_root((Object *)survivor);
    new_node(); /* unrooted garbage */

    kl_enter_safepoint();
    gc_cms_collect(); /* normal: build at STW-1 + audit at Remark */
    test_cond("snapshot: normal cycle audits clean",
              gc.cycle == 1 && gc.stats.last.fallback == 0 && !gc.snap_active);
    gc_wb_force_full();
    gc_cms_collect(); /* fallback: discard, no audit */
    test_cond("snapshot: fallback cycle discards the bitmap",
              gc.cycle == 2 && gc.stats.last.fallback == 1 && !gc.snap_active);
    leave_safepoint();
    teardown();
}
#endif /* !NDEBUG */

/*---------------------------------------------------------------------------+
 |   Trigger model: minor growth + full-GC pressure valve (§9.1)             |
 +---------------------------------------------------------------------------*/

/* recompute the triggers from a fake live size, as a collection would */
static void retune(size_t live)
{
    gc.stats.last.alive_size = live;
    gc.stats.last.old_size = 0;
    gc_post_collect(gc_now_ms(), 0, 0, 0);
}

/* the valve sits at max_size - headroom; small heaps fall back to the cap */
static void test_major_base_table(void)
{
    setup();
    gc.mode = GC_MODE_CMS;

    /* 1G: headroom = 204.8M (ratio share above the 8M floor), valve 819.2M */
    gc.max_size = (size_t)1 << 30;
    test_cond("valve: 1G headroom 204.8M", gc_major_headroom() == ((size_t)1 << 30) / 100 * 20);
    test_cond("valve: 1G base 819.2M", gc_major_base() == gc.max_size - gc_major_headroom());

    /* 16M: ratio share 3.2M below the 8M floor -> headroom 8M, valve 8M */
    gc.max_size = (size_t)16 << 20;
    test_cond("valve: 16M headroom floored at 8M", gc_major_headroom() == ((size_t)8 << 20));
    test_cond("valve: 16M base 8M", gc_major_base() == ((size_t)8 << 20));

    /* 8M and below: headroom >= max, the valve is the hard cap itself */
    gc.max_size = (size_t)8 << 20;
    test_cond("valve: 8M base at max", gc_major_base() == gc.max_size);
    gc.max_size = (size_t)4 << 20;
    test_cond("valve: 4M base at max", gc_major_base() == gc.max_size);
    teardown();
}

/* the minor trigger grows over live but never passes the valve base */
static void test_minor_cap_and_valve(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.minor_percent = 100;
    gc.max_size = (size_t)64 << 20; /* headroom 12.8M, base 51.2M */

    /* live 10M: minor = live + live/100*100 (divide first, truncates), below base */
    retune((size_t)10 << 20);
    size_t expect = ((size_t)10 << 20) + ((size_t)10 << 20) / 100 * 100;
    test_cond("minor: 2x live below the valve", gc.minor_trigger == expect);
    test_cond("valve: at base while live is low", gc.major_trigger == gc_major_base());

    /* live 40M: minor would be 80M, capped at the base 51.2M */
    retune((size_t)40 << 20);
    test_cond("minor: capped at the valve base", gc.minor_trigger == gc_major_base());
    test_cond("minor: never above major", gc.minor_trigger <= gc.major_trigger);
    teardown();
}

/* live near the valve defers it to the hard cap; a drop restores it */
static void test_valve_anti_thrash(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.minor_percent = 100;
    gc.max_size = (size_t)64 << 20; /* base 51.2M, headroom 12.8M */

    /* live 48M: 48 + 6.4 > 51.2 -> valve deferred to the hard cap */
    retune((size_t)48 << 20);
    test_cond("anti-thrash: valve deferred to max", gc.major_trigger == gc.max_size);
    test_cond("anti-thrash: minor still capped at base", gc.minor_trigger == gc_major_base());

    /* live drops back: the valve returns to base */
    retune((size_t)10 << 20);
    test_cond("anti-thrash: valve restored when live drops", gc.major_trigger == gc_major_base());
    teardown();
}

/* the gate sets force_full at the valve; incoming bytes count toward it */
/*
 * Async minor trigger (§9.2, step 4.5-A): the gate kicks the GC thread without
 * waiting. No GC thread runs in the whitebox, so a synchronous wait here would
 * hang; the test completing proves the kick returns at once.
 */
static void test_cms_kick_async(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.gate_open = 1;
    gc.max_size = (size_t)1 << 30;
    gc.major_trigger = (size_t)8 << 20;
    gc.minor_trigger = (size_t)4 << 20;
    gc.requests = 0;
    gc.done = 0;

    /* below the minor trigger: no request */
    gc_switch(GC_DONE);
    gc.used_size = (size_t)1 << 20;
    gc_cms_alloc_gate(0);
    test_cond("kick: below trigger registers nothing", gc.requests == 0);

    /* at the trigger from DONE: one async request, no wait (done untouched) */
    gc.used_size = (size_t)4 << 20;
    gc_cms_alloc_gate(0);
    test_cond("kick: minor trigger registers one request", gc.requests == 1 && gc.done == 0);

    /* a pending request is not duplicated while the cycle is outstanding */
    gc_cms_alloc_gate(0);
    test_cond("kick: pending request not duplicated", gc.requests == 1);

    /* a non-DONE state never kicks (a running cycle serves the trigger) */
    gc_switch(GC_CO_MARK);
    gc_cms_alloc_gate(0);
    test_cond("kick: running cycle not re-kicked", gc.requests == 1);

    /* once the GC thread serves the cycle, the next trigger registers again */
    gc_switch(GC_DONE);
    gc.done = gc.requests;
    gc_cms_alloc_gate(0);
    test_cond("kick: after service a new request registers", gc.requests == 2 && gc.done == 1);
    teardown();
}

/*
 * gh-151 exit hang: an async cms cycle outstanding at exit must be drained
 * before the scheduler is torn down. The cycle still needs a stop-the-world
 * handshake, but koala_finalize's pthread_join never enters a safepoint, so
 * gc_wait_stopped would wait forever. gc_quiesce counts the caller as stopped
 * (here the sole mutator) so the handshake completes, then waits for done.
 */
static void test_gc_quiesce_drain(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.gate_open = 1;
    gc.max_size = (size_t)1 << 30;
    gc.major_trigger = (size_t)8 << 20;
    gc.minor_trigger = (size_t)4 << 20;

    /* nothing pending: quiesce drains nothing and closes the trigger gate */
    gc_quiesce();
    test_cond("quiesce: idle drains nothing", gc.done == gc.requests);
    test_cond("quiesce: closes the trigger gate", gc.gate_open == 0);

    /*
     * one async request outstanding: the GC thread blocks in gc_wait_stopped
     * (the sole mutator is not stopped yet); quiesce enters a safepoint so the
     * handshake completes, then waits until the cycle publishes done
     */
    gc.gate_open = 1;
    gc_cms_kick();
    test_cond("quiesce: kick registers one request", gc.requests == 1);
    gc_quiesce();
    test_cond("quiesce: in-flight cycle drained", gc.done == gc.requests);
    test_cond("quiesce: collector back to DONE", GC_STATE_GET() == GC_DONE);
    test_cond("quiesce: caller left the safepoint", gc.nstopped == 0);

    teardown();

    /* idempotent once gc_fini_fast ran: returns without touching the heap */
    gc_quiesce();
    test_cond("quiesce: no-op after gc_fini_fast", gc.stopped == 1);
}

static void test_gate_major_force_full(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.gate_open = 1;
    gc.max_size = (size_t)1 << 30;
    gc.minor_trigger = (size_t)16 << 20;
    gc.major_trigger = (size_t)8 << 20;

    /* CO_MARK keeps the gate from collecting: only force_full is observable */
    gc_switch(GC_CO_MARK);
    gc.used_size = (size_t)4 << 20;
    gc_cms_alloc_gate(0);
    test_cond("gate: below valve keeps force_full clear", gc_wb_force_full_get() == 0);

    gc.used_size = (size_t)8 << 20;
    gc_cms_alloc_gate(0);
    test_cond("gate: at valve sets force_full", gc_wb_force_full_get() == 1);
    gc_wb_force_full_reset();

    /* a large incoming block counts toward the valve */
    gc.used_size = (size_t)4 << 20;
    gc_cms_alloc_gate((size_t)4 << 20);
    test_cond("gate: incoming bytes count toward the valve", gc_wb_force_full_get() == 1);
    gc_wb_force_full_reset();
    teardown();
}

/* stw keeps the old rule: floor min_trigger, cap max_size, no valve */
static void test_stw_trigger_unchanged(void)
{
    setup(); /* default mode stw */
    gc.minor_percent = 100;
    gc.max_size = (size_t)4 << 20;

    retune(0);
    test_cond("stw: minor floored then capped at max", gc.minor_trigger == gc.max_size);
    teardown();
}

/* the valve ratio is fixed at 80% of max; KOALA_GC_MAJOR was removed */
static void test_valve_fixed_ratio(void)
{
    setenv("KOALA_GC_MAJOR", "10", 1);
    setup();
    gc.max_size = (size_t)1 << 30;
    test_cond("valve: fixed 80%, stray env ignored (low)",
              gc_major_headroom() == ((size_t)1 << 30) / 100 * 20);
    teardown();

    setenv("KOALA_GC_MAJOR", "99", 1);
    setup();
    gc.max_size = (size_t)1 << 30;
    test_cond("valve: fixed 80%, stray env ignored (high)",
              gc_major_headroom() == ((size_t)1 << 30) / 100 * 20);
    teardown();
    unsetenv("KOALA_GC_MAJOR");
}

/*---------------------------------------------------------------------------+
 |   B1: TaskStruct metadata vs release_exec (issue gh-146 step 3 defect)     |
 +---------------------------------------------------------------------------*/

/*
 * B1: STW-1 must mark the TaskStruct metadata of every live G. release_exec
 * frees args during CO_MARK, possibly before the gray ks is scanned, so the
 * metadata cannot wait for the gray scan. The ks type here has no _mark: the
 * gray scan contributes nothing, exactly like the fixed kl_g_mark skipping the
 * metadata during CO_MARK (vm.c is not linked into this test).
 */
static TypeObject test_task_type = { .name = "TestTask" };

static void test_g_meta_stw1(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_epoch = 1;

    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    memset(ks, 0, sizeof(*ks));
    INIT_OBJECT_HEAD(ks, &test_task_type, 0);

    Node *fn = new_node();
    Node *victim = new_node();
    TValue *args = malloc(sizeof(TValue));
    args[0] = obj_value((Object *)victim);
    ks->task.fn = (Object *)fn;
    ks->task.args = args;
    ks->task.nargs = 1;
    ks->task.result = nil_value;
    init_list(&ks->task.all_link);
    list_push_back(&all_g, &ks->task.all_link);

    /* STW-1: world stopped, every live G's metadata must be marked here */
    gc_switch(GC_MARK_ROOTS);
    gc_mark_roots_cms();

    test_cond("B1: STW-1 marks the args ref", GC_COLOR_GET(GC_HEADER(victim)) != GC_COLOR_WHITE);
    test_cond("B1: STW-1 marks fn", GC_COLOR_GET(GC_HEADER(fn)) != GC_COLOR_WHITE);

    /* the G ends during CO_MARK: release_exec frees args before the gray scan */
    free(args);
    ks->task.args = NULL;
    ks->task.fn = NULL;
    ks->task.nargs = 0;
    gc_switch(GC_CO_MARK);
    gc_scan();

    test_cond("B1: gray ks scanned black without metadata", GC_COLOR_GET(GC_HEADER(ks)) == GC_COLOR_BLACK);
    test_cond("B1: args ref survives the free", GC_COLOR_GET(GC_HEADER(victim)) == GC_COLOR_BLACK);

    list_remove(&ks->task.all_link);
    teardown();
}

/*
 * B1/B1-R guard mirror: the production kl_g_mark (vm.c, not linked here) marks
 * result/group in every phase but skips fn/args/nargs during CO_MARK. Mirror
 * that shape and poison fn/args after STW-1: any read of them during the
 * CO_MARK gray scan would fault, while result/group must still be marked.
 */
static void test_task_mark(Object *obj)
{
    KoalaState *ks = (KoalaState *)obj;
    gc_g_mark_stable(ks);
    if (!gc_is_co_mark()) gc_g_mark_meta(ks);
}

static TypeObject test_task_guard_type = { .name = "TestTaskGuard", ._mark = test_task_mark };

static void test_g_meta_co_mark_skip(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_epoch = 1;

    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    memset(ks, 0, sizeof(*ks));
    INIT_OBJECT_HEAD(ks, &test_task_guard_type, 0);

    Node *victim = new_node();
    TValue *args = malloc(sizeof(TValue));
    args[0] = obj_value((Object *)victim);
    ks->task.args = args;
    ks->task.nargs = 1;
    init_list(&ks->task.all_link);
    list_push_back(&all_g, &ks->task.all_link);

    /* allocated white now, referenced only after STW-1 (finish during CO_MARK) */
    Node *res = new_node();
    Node *grp = new_node();

    gc_switch(GC_MARK_ROOTS);
    gc_mark_roots_cms();
    test_cond("B1 guard: STW-1 marks the args ref", GC_COLOR_GET(GC_HEADER(victim)) != GC_COLOR_WHITE);

    /* poison the volatile fields: a CO_MARK gray scan reading them would fault */
    free(args);
    ks->task.args = (TValue *)(uintptr_t)16;
    ks->task.fn = (Object *)(uintptr_t)16;
    ks->task.nargs = 1;

    /* finish during CO_MARK: result/group are white but must still be marked */
    ks->task.result = obj_value((Object *)res);
    ks->task.group = (struct _GroupObject *)grp;

    gc_switch(GC_CO_MARK);
    gc_scan();
    test_cond("B1 guard: ks black without reading fn/args", GC_COLOR_GET(GC_HEADER(ks)) == GC_COLOR_BLACK);
    test_cond("B1-R guard: CO_MARK marks result", GC_COLOR_GET(GC_HEADER(res)) != GC_COLOR_WHITE);
    test_cond("B1-R guard: CO_MARK marks group", GC_COLOR_GET(GC_HEADER(grp)) != GC_COLOR_WHITE);

    list_remove(&ks->task.all_link);
    teardown();
}

/*
 * B1-R regression: a finished G is out of sched.all, so STW-1 never visits its
 * ks; in a later cycle the ks is reached only by the Task object's gray scan
 * and its result (an old, white reference) must be marked there. Also check
 * the seqlock publish used by finish (gc_wb_store_one).
 */
static void test_g_result_finished(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_epoch = 1;

    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    memset(ks, 0, sizeof(*ks));
    INIT_OBJECT_HEAD(ks, &test_task_guard_type, 0);
    init_list(&ks->task.all_link);

    /* the outcome of a previous cycle: white after the color reset */
    Node *res = new_node();
    ks->task.result = obj_value((Object *)res);

    /* cycle N+1: ks is NOT in all_g (finish removed it), STW-1 misses it */
    gc_switch(GC_MARK_ROOTS);
    gc_mark_roots_cms();
    test_cond("B1-R: STW-1 does not visit a finished ks", GC_COLOR_GET(GC_HEADER(res)) == GC_COLOR_WHITE);

    /* the Task object grays the ks during CO_MARK; the scan must mark result */
    gc_switch(GC_CO_MARK);
    gc_mark(ks);
    gc_scan();
    test_cond("B1-R: gray scan marks the finished result", GC_COLOR_GET(GC_HEADER(res)) == GC_COLOR_BLACK);

    /* finish's publish: seqlock during CO_MARK, plain store otherwise */
    Node *res2 = new_node();
    gc_wb_store_one(&ks->task.result, obj_value((Object *)res2));
    test_cond("B1-R: store_one publishes during CO_MARK", ks->task.result.obj == (Object *)res2);
    gc_switch(GC_DONE);
    Node *res3 = new_node();
    gc_wb_store_one(&ks->task.result, obj_value((Object *)res3));
    test_cond("B1-R: store_one plain store outside CO_MARK", ks->task.result.obj == (Object *)res3);

    teardown();
}

/*
 * gh-150 regression: the claim's CAS may land after the switch-in channel
 * covered the G and let it resume (or finish). Orchestrate that window
 * deterministically with the real production pieces: the epoch pre-test sees a
 * lagging epoch, the real switch-in channel covers the G and publishes, then
 * the GC's CAS (kl_g_claim_try) wins on the released flag and must re-check the
 * epoch and drop the claim instead of handing the stack to the scanner.
 */
static void test_claim_stale_epoch(void)
{
    setup();
    gc.mode = GC_MODE_CMS;
    gc.snap_epoch = 2;

    KoalaState ks;
    memset(&ks, 0, sizeof(ks));
    TValue slot = nil_value;
    ks.stack_base = &slot;
    ks.stack_top = &slot; /* empty value range: the switch-in shades nothing */

    /* positive control: lagging epoch, unclaimed -> held for the GC scan */
    atomic_store_explicit(&ks.gc_epoch, 1, memory_order_relaxed);
    test_cond("gh-150: lagging G claimed", kl_g_claim_try(&ks, 2) == 1);
    test_cond("gh-150: claim held", atomic_load_explicit(&ks.gc_scanning, memory_order_acquire) == 1);

    /* the GC scan publishes: epoch stamped, claim released */
    gc_stack_scan_done(&ks);
    test_cond("gh-150: scan stamps epoch", atomic_load_explicit(&ks.gc_epoch, memory_order_acquire) == 2);
    test_cond("gh-150: scan releases claim", atomic_load_explicit(&ks.gc_scanning, memory_order_acquire) == 0);

    /* a held claim blocks a second claimer and is left untouched */
    atomic_store_explicit(&ks.gc_scanning, 1, memory_order_relaxed);
    test_cond("gh-150: held claim not stolen", kl_g_claim_try(&ks, 2) == 0);
    test_cond("gh-150: held claim untouched", atomic_load_explicit(&ks.gc_scanning, memory_order_acquire) == 1);
    atomic_store_explicit(&ks.gc_scanning, 0, memory_order_release);

    /*
     * The race window: reset to the pre-test state (epoch lags, unclaimed),
     * let the real switch-in channel cover the G, then run the GC's CAS.
     */
    atomic_store_explicit(&ks.gc_epoch, 1, memory_order_relaxed);
    gc_switch(GC_CO_MARK);
    gc_stack_scan_switch_in(&ks);
    test_cond("gh-150: switch-in stamps epoch", atomic_load_explicit(&ks.gc_epoch, memory_order_acquire) == 2);
    test_cond("gh-150: switch-in releases claim", atomic_load_explicit(&ks.gc_scanning, memory_order_acquire) == 0);

    /* the CAS wins on the released flag: the claim must re-check and drop */
    test_cond("gh-150: stale claim dropped", kl_g_claim_try(&ks, 2) == 0);
    test_cond("gh-150: stale claim released", atomic_load_explicit(&ks.gc_scanning, memory_order_acquire) == 0);

    teardown();
}

int main(void)
{
    test_plain_store();
    test_shade_record();
    test_black_host_skip();
    test_scalar_no_record();
    test_gc_wb_values_move();
    test_store_ptr();
    test_shade_ptr();
    test_shade_batch();
    test_instance_field_store();
    test_list_append_scan_unit();
    test_list_array_replace();
    test_a1_scan_blacken_after();
    test_a1_gray_shades_midscan();
    test_c2_shared_view_append();
    test_co_mark_drains();
    test_remark_consumes_records();
    test_co_sweep_takeaway();
    test_co_sweep_full_list();
    test_co_sweep_mixed_lists();
    test_sweep_on_take();
    test_sweep_on_take_g2();
    test_co_sweep_large();
    test_co_sweep_large_batch();
    test_fallback_full();
    test_g4_force_full_persists();
    test_stats_pauses_fallbacks();
#ifndef NDEBUG
    test_verify_e3_pass();
    test_verify_e3_missed_mark();
    test_verify_e3_gray_deque();
    test_verify_e3_stray_gray();
    test_verify_full_cycle();
    test_snapshot_pass();
    test_snapshot_missed_mark();
    test_snapshot_full_cycle();
#endif
    test_major_base_table();
    test_minor_cap_and_valve();
    test_valve_anti_thrash();
    test_gate_major_force_full();
    test_cms_kick_async();
    test_gc_quiesce_drain();
    test_stw_trigger_unchanged();
    test_valve_fixed_ratio();
    test_g_meta_stw1();
    test_g_meta_co_mark_skip();
    test_g_result_finished();
    test_claim_stale_epoch();
    test_report();
    return 0;
}