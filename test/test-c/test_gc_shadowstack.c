/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "gc.h"
#include "co/co.h"
#include "shadowstack.h"
#include "testhelp.h"

/* gc_mark_value skips type objects; gc_cms.c references type_type */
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

/* cms-only claim channel: the scheduler is stubbed here, no frozen G to scan */
int kl_g_claim_frozen(KoalaState **out, int max, uint32_t snap_epoch)
{
    (void)out;
    (void)max;
    (void)snap_epoch;
    return 0;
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

static void node_free(Object *obj)
{
    (void)obj;
    freed++;
}

static TypeObject node_type = {
    .name = "Node",
    ._free = node_free,
};

static Object *new_node(void)
{
    Object *obj = gc_alloc(sizeof(Object));
    INIT_OBJECT_HEAD(obj, &node_type, 0);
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

int main(void)
{
    gc_init();
    init_root();

    protect_and_return(1);
    test_cond("early return restores shadow stack", ts.current->shadow == NULL);
    gc_collect();
    test_cond("early return releases all protected objects", freed == 4);

    freed = 0;
    protect_and_return(0);
    test_cond("normal return restores shadow stack", ts.current->shadow == NULL);
    gc_collect();
    test_cond("normal return releases all protected objects", freed == 4);

    gc_fini();
    test_report();
    return 0;
}
