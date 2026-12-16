/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gc.h"
#include "co/co.h"
#include "shadowstack.h"
#include "testhelp.h"

/* gc_mark_value skips type objects; gc.c references type_type */
TypeObject type_type;

/* the roots: one G on a P */
static TValue stack[1];

static void root_mark(Object *self) { gc_mark_stack((KoalaState *)self); }

static TypeObject root_type = {
    .name = "Task",
    ._mark = root_mark,
};

static Processor proc;
static ThreadState ts = { .p = &proc };

ThreadState *kl_m_current(void) { return &ts; }

/* the GC thread finds the roots through the P array: just `proc` */
int kl_p_count(void) { return 1; }

Processor *kl_p_at(int id)
{
    (void)id;
    return &proc;
}

/* the alive G: just the root one */
static List all_g;

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &all_g) mark(ks);
}

static void init_root(void)
{
    gc_mcache_init(&proc.mc, 0);
    init_list(&all_g);
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &root_type, 0);
    ks->stack_base = stack;
    ks->stack_top = stack;
    list_push_back(&all_g, &ks->task.all_link);
    ts.current = ks;
}

static int freed;

/* every node carries a unique integer id, read in _free while the node is
 * still valid; tests compare ids, never pointers of freed nodes */
typedef struct _IdNode {
    OBJECT_HEAD
    int id;
} IdNode;

static int next_id;
#define FL_MAX 16
static int fl[FL_MAX];
static int nfl;
/* VALUES blocks freed since the last fl_reset (gc on_free hook) */
static int values_freed;

static void on_free(void *ptr, int kind, size_t size)
{
    (void)ptr;
    (void)size;
    if (kind == GC_KIND_VALUES) values_freed++;
}

static void fl_reset(void)
{
    freed = 0;
    nfl = 0;
    values_freed = 0;
}

static int fl_has(int id)
{
    for (int i = 0; i < nfl; i++) {
        if (fl[i] == id) return 1;
    }
    return 0;
}

static void node_free(Object *obj)
{
    if (nfl < FL_MAX) fl[nfl++] = ((IdNode *)obj)->id;
    freed++;
}

static TypeObject node_type = {
    .name = "Node",
    ._free = node_free,
};

static Object *new_node(void)
{
    IdNode *n = gc_alloc(sizeof(IdNode));
    INIT_OBJECT_HEAD(n, &node_type, 0);
    n->id = ++next_id;
    Object *obj = (Object *)n;
    return obj;
}

static void protect_and_return(int early)
{
    Object *a = new_node();
    Object *b = NULL;
    Object *c = NULL;
    kl_gc_protect(&a, &b);
    kl_gc_protect(&c);
    b = new_node();
    c = new_node();
    gc_collect();
    test_cond("multiple protected objects survive", freed == 0);

    {
        Object *d = new_node();
        kl_gc_protect(&d);
        gc_collect();
        test_cond("nested protected object survives", freed == 0);
        if (early) return;
    }

    gc_collect();
    test_cond("nested scope releases its protection", freed == 1);
}

/* the identities a test expects, kept outside any GC root */
static int ida;
static int idb;

static int node_id(TValue *v) { return ((IdNode *)v->obj)->id; }

/* docs §5.2 (1): kl_gc_protect_value is a SNAPSHOT. Replacing the TValue
 * does not move the protection: A stays, the unprotected B is freed. v is
 * never used after the collection (it would name a freed node). */
static void pv_snapshot_scope(void)
{
    TValue v = obj_value(new_node());
    ida = node_id(&v);
    kl_gc_protect_value(v);
    v = obj_value(new_node());
    idb = node_id(&v);
    gc_collect();
    test_cond("protect_value snapshot: A survives, B freed",
              !fl_has(ida) && fl_has(idb) && freed == 1);
}

static void protect_value_snapshot(void)
{
    gc_collect(); /* baseline: nothing left from earlier tests */
    fl_reset();
    pv_snapshot_scope();
    test_cond("protect_value snapshot: shadow stack restored", ts.current->shadow == NULL);
    gc_collect();
    test_cond("protect_value snapshot: A freed after the scope", fl_has(ida) && freed == 2);
}

/* docs §5.2 (2): after replacing, protect again BEFORE any collection: both
 * the snapshot A and the replacement B survive, both go with the scope */
static void pv_reprotect_scope(void)
{
    TValue v = obj_value(new_node());
    ida = node_id(&v);
    kl_gc_protect_value(v);
    v = obj_value(new_node());
    idb = node_id(&v);
    kl_gc_protect_value(v);
    gc_collect();
    test_cond("protect_value re-protect: A and B survive", freed == 0);
}

static void protect_value_reprotect(void)
{
    gc_collect();
    fl_reset();
    pv_reprotect_scope();
    test_cond("protect_value re-protect: shadow stack restored", ts.current->shadow == NULL);
    gc_collect();
    test_cond("protect_value re-protect: A and B freed after the scope",
              fl_has(ida) && fl_has(idb) && freed == 2);
}

/* docs §5.2 (3): a standalone VALUES block-head pointer protected through
 * the shadow stack keeps the block and its children alive; the slot is read
 * at mark time, so setting it to NULL releases everything */
static void pv_values_scope(void)
{
    TValue *vals = NULL;
    kl_gc_protect(&vals);
    vals = gc_alloc_values(2);
    vals[0] = obj_value(new_node());
    vals[1] = obj_value(new_node());
    ida = node_id(&vals[0]);
    idb = node_id(&vals[1]);
    gc_collect();
    test_cond("values ptr: protected VALUES keeps its children", freed == 0 && values_freed == 0);
    vals = NULL;
    gc_collect();
    test_cond("values ptr: NULL slot releases both children",
              fl_has(ida) && fl_has(idb) && freed == 2 && values_freed == 1);
}

static void protect_values_ptr(void)
{
    gc_collect();
    fl_reset();
    pv_values_scope();
    test_cond("values ptr: shadow stack restored", ts.current->shadow == NULL);
}

int main(void)
{
    gc_init();
    static const GCHooks hooks = { .on_free = on_free };
    gc_set_hooks(&hooks);
    init_root();

    gc_ready();
    protect_and_return(1);
    test_cond("early return restores shadow stack", ts.current->shadow == NULL);
    gc_collect();
    test_cond("early return releases all protected objects", freed == 4);

    freed = 0;
    protect_and_return(0);
    test_cond("normal return restores shadow stack", ts.current->shadow == NULL);
    gc_collect();
    test_cond("normal return releases all protected objects", freed == 4);

    protect_value_snapshot();
    protect_value_reprotect();
    protect_values_ptr();

    gc_fini();
    test_report();
    return 0;
}
