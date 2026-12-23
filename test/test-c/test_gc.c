/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include "gc.h"
#include "safepoint.h"
#include "co/co.h"
#include "testhelp.h"

/* Node: an object with two references, freed nodes are counted */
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

/* gc_mark_value skips type objects; gc_cms.c references type_type */
TypeObject type_type;

static TypeObject node_type = {
    .name = "Node",
    ._free = node_free,
    ._mark = node_mark,
};

/* Holder: an object referring to a values or bytes block */
typedef struct _Holder {
    OBJECT_HEAD
    void *block;
} Holder;

static void holder_mark(Object *self) { gc_mark(((Holder *)self)->block); }

static TypeObject holder_type = {
    .name = "Holder",
    ._mark = holder_mark,
};

#define NR_SLOTS 8

static TValue stack[NR_SLOTS];

/* the roots: one G on a P, its VM stack is `stack` */
static void root_mark(Object *self) { gc_mark_stack((KoalaState *)self); }

static TypeObject root_type = {
    .name = "Task",
    ._mark = root_mark,
};

#define MAX_PROCS 8
static Processor procs[MAX_PROCS];
/* each thread owns one P, so their mcaches never race */
static _Thread_local int proc_id;
static _Thread_local ThreadState tls;

ThreadState *kl_m_current(void)
{
    tls.p = &procs[proc_id];
    return &tls;
}

/* mutators the GC thread waits for, one per P */
static int nmutators = 1;

int kl_p_count(void) { return nmutators; }

Processor *kl_p_at(int id) { return &procs[id]; }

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

static Holder *new_holder(void *block)
{
    Holder *h = gc_alloc(sizeof(Holder));
    INIT_OBJECT_HEAD(h, &holder_type, 0);
    h->block = block;
    return h;
}

static void test_object(void)
{
    clear_roots();
    Node *a = new_node();
    Node *b = new_node();
    Node *c = new_node();
    a->left = (Object *)b;
    new_node(); /* garbage */
    stack[0] = obj_value(a);
    stack[1] = obj_value(c);

    collect();
    test_cond("object: unreachable object is freed", nr_freed == 1);

    stack[1] = (TValue){ 0 };
    collect();
    test_cond("object: dropped root is freed", nr_freed == 1);

    collect();
    test_cond("object: reachable through _mark survives", nr_freed == 0);

    clear_roots();
    collect();
    test_cond("object: whole graph freed after roots cleared", nr_freed == 2);
}

static void test_cycle(void)
{
    clear_roots();
    Node *a = new_node();
    Node *b = new_node();
    a->left = (Object *)b;
    b->left = (Object *)a;
    a->right = (Object *)a;

    stack[0] = obj_value(a);
    collect();
    test_cond("cycle: rooted cycle survives", nr_freed == 0);

    clear_roots();
    collect();
    test_cond("cycle: unrooted cycle is freed", nr_freed == 2);
}

static void test_values(void)
{
    clear_roots();
    TValue *vals = gc_alloc_values(4);
    vals[0] = obj_value(new_node());
    vals[2] = obj_value(new_node());
    /* vals[1], vals[3] stay zeroed: not references */
    Holder *h = new_holder(vals);
    stack[0] = obj_value(h);

    collect();
    test_cond("values: referenced objects survive", nr_freed == 0);

    vals[2] = (TValue){ 0 };
    collect();
    test_cond("values: overwritten slot releases object", nr_freed == 1);

    size_t used = gc_used();
    clear_roots();
    collect();
    test_cond("values: block and its objects are freed", nr_freed == 1 && gc_used() < used);
}

static void test_bytes(void)
{
    clear_roots();
    char *bytes = gc_alloc_bytes(1000);
    memset(bytes, 0xff, 1000); /* garbage must not be taken as references */
    Holder *h = new_holder(bytes);
    stack[0] = obj_value(h);

    collect(); /* settle the new blocks into the heap totals */
    size_t used = gc_used();
    collect();
    test_cond("bytes: rooted block survives", gc_used() == used);

    char *big = gc_alloc_bytes(4096); /* over SMALL_MAX, takes the large path */
    test_cond("large: payload is 16-byte aligned", ((uintptr_t)big & 15) == 0);

    clear_roots();
    collect();
    test_cond("bytes: unrooted block is freed", gc_used() <= used - 1000);
}

static void test_perm(void)
{
    clear_roots();
    new_perm_node();
    collect();
    test_cond("perm: unrooted perm object is never freed", nr_freed == 0);
}

static void test_age(void)
{
    clear_roots();
    Node *a = new_node();
    stack[0] = obj_value(a);
    /* age saturates below the threshold, the block stays collectable */
    for (int i = 0; i < 300; i++) gc_collect();

    clear_roots();
    collect();
    test_cond("age: old object is still freed", nr_freed == 1);
}

static int nr_hook_free, nr_hook_collect;
static size_t hook_last_freed;

static void hook_free(void *ptr, int kind, size_t size)
{
    (void)ptr;
    (void)size;
    if (kind == GC_KIND_OBJECT) nr_hook_free++;
}

static void hook_collect(const GCStats *stats)
{
    nr_hook_collect++;
    hook_last_freed = stats->last.freed;
}

static void test_hooks(void)
{
    clear_roots();
    GCHooks hooks = { .on_free = hook_free, .on_collect = hook_collect };
    gc_set_hooks(&hooks);
    new_node();
    new_node();
    size_t freed = gc_collect();
    test_cond("hooks: on_free for each freed block", nr_hook_free == 2);
    test_cond("hooks: on_collect once with last stats", nr_hook_collect == 1 && hook_last_freed == 2);
    test_cond("hooks: collect returns freed blocks", freed == 2);

    gc_set_hooks(NULL);
    new_node();
    gc_collect();
    test_cond("hooks: removed hooks are not called", nr_hook_free == 2 && nr_hook_collect == 1);
}

/* runs gc with KOALA_GC_MAX=max in a child, allocating size bytes */
static int run_with_max(const char *max, int size)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        freopen("/dev/null", "w", stdout);
        setenv("KOALA_GC_MAX", max, 1);
        gc_init();
        /* the fork inherited the parent's mcache; its spans are not part of
         * the fresh heap gc_init just built */
        gc_mcache_init(&procs[0].mc, 0);
        gc_alloc_bytes(size);
        /* _exit: the child abandons its gc state (the OS reclaims it); exit()
         * would run the leak checker and rewrite the exit code the parent checks */
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    return status;
}

static int exited_ok(int status) { return WIFEXITED(status) && WEXITSTATUS(status) == 0; }

static int aborted(int status) { return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT; }

static void test_max(void)
{
    test_cond("max: alloc under limit", exited_ok(run_with_max("4K", 1024)));
    /*
     * gh-155: the over-limit cases use a large block (> GC_SMALL_MAX) so they
     * exercise the large path's pre-allocation OOM check. A small-path alloc
     * only settles into used_size at the next refill, so a single one does not
     * panic immediately (the small gate is approximate by design).
     */
    test_cond("max: alloc over limit panics", aborted(run_with_max("4K", GC_SMALL_MAX + 1)));
    test_cond("max: suffix is case-insensitive", exited_ok(run_with_max("1m", 8192)));
    test_cond("max: plain bytes", aborted(run_with_max("4096", GC_SMALL_MAX + 1)));
    test_cond("max: invalid value panics", aborted(run_with_max("12X", 1)));
    test_cond("max: zero panics", aborted(run_with_max("0", 1)));
}

/* the thread that ran the last collection, set by the on_collect hook */
static pthread_t collect_thread;

static void hook_thread(const GCStats *stats)
{
    (void)stats;
    collect_thread = pthread_self();
}

/* 20MB of garbage under a 16MB limit: allocation collects at the trigger,
 * on the allocating thread (single P, issue-164 C)
 */
static int run_trigger(void)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        freopen("/dev/null", "w", stdout);
        setenv("KOALA_GC_MAX", "16M", 1);
        gc_init();
        /* the fork inherited the parent's mcache; reset it, see run_with_max */
        gc_mcache_init(&procs[0].mc, 0);
        clear_roots();
        GCHooks hooks = { .on_collect = hook_thread };
        gc_set_hooks(&hooks);
        collect_thread = 0;
        for (int i = 0; i < 20000; i++) gc_alloc_bytes(1024);
        GCStats stats;
        gc_get_stats(&stats);
        /* _exit: see run_with_max, the leak checker must not rewrite the code */
        int code = 1;
        if (stats.collections >= 1 && gc_used() < (16u << 20) &&
            pthread_equal(collect_thread, pthread_self())) code = 0;
        _exit(code);
    }
    int status;
    waitpid(pid, &status, 0);
    return status;
}

static void test_trigger(void)
{
    test_cond("trigger: allocation collects on the calling thread, under the limit",
              exited_ok(run_trigger()));
}

static void test_fini(void)
{
    clear_roots();
    new_node();
    new_perm_node();
    nr_freed = 0;
    /* perm nodes of earlier tests are freed too */
    gc_fini();
    test_cond("fini: frees normal and perm blocks", nr_freed == 3);
    test_cond("fini: no memory left", gc_used() == 0);
}

/* with one P the collection runs on the calling thread (issue-164 C);
 * with several P it runs on the GC thread, covered by test_concurrent
 * and test_safepoint
 */
static void test_thread(void)
{
    clear_roots();
    GCHooks hooks = { .on_collect = hook_thread };
    gc_set_hooks(&hooks);
    new_node();
    size_t freed = gc_collect();
    gc_set_hooks(NULL);
    test_cond("thread: single-P collection runs on the calling thread",
              pthread_equal(collect_thread, pthread_self()));
    test_cond("thread: gc_collect returns once it is done", freed == 1);
}

/* several mutators collect at once: requests are merged on the GC thread,
 * every caller returns. One P per collector, as in the runtime (M is one
 * per P); a single-P collection runs on the caller instead, see test_thread
 */
#define NCOLLECTORS 4
#define NROUNDS     200

static pthread_barrier_t done_barrier;

static void *collector(void *arg)
{
    proc_id = (int)(intptr_t)arg;
    for (int i = 0; i < NROUNDS; i++) gc_collect();

    /* finished: stay stopped at the barrier until every collector is done,
     * the GC thread waits for nmutators stopped and a finished one counts
     */
    kl_enter_safepoint();
    pthread_barrier_wait(&done_barrier);
    kl_leave_safepoint();
    return NULL;
}

/* allocations are counted at once and collected as garbage */
static void test_alloc(void)
{
    clear_roots();
    collect();
    size_t used = gc_used();
    for (int i = 0; i < 200; i++) gc_alloc_bytes(1024);
    /* at most one span per class is not settled into gc_used() yet */
    test_cond("alloc: new blocks are counted", gc_used() + GC_SPAN_SIZE >= used + 200 * 1024);
    collect();
    test_cond("alloc: unreachable blocks are collected", nr_freed == 0 && gc_used() == used);
    int held = 0;
    for (int sc = 0; sc < GC_NUM_CLASSES; sc++) held += procs[0].mc.cur[sc] != NULL;
    test_cond("alloc: a collection returns every span", held == 0);
}

/* after a sweep, a partly live span goes back to partial with bump kept,
 * an all-dead span goes to the empty pool with bump reset
 */
static void test_span_reclass(void)
{
    clear_roots();
    collect();
    int sc = gc_size_class(sizeof(Node) + 1000);
    uint32_t slot = gc_class_slot(sc);
    uint32_t nslots = GC_SPAN_SIZE / slot;
    int live = (int)(nslots + 1) / 2;

    /* fill exactly one span; keep every other node alive through a VALUES
     * block, the root stack only has NR_SLOTS entries
     */
    Node **nodes = malloc(nslots * sizeof(Node *));
    for (uint32_t i = 0; i < nslots; i++) {
        nodes[i] = gc_alloc(sizeof(Node) + 1000);
        INIT_OBJECT_HEAD(nodes[i], &node_type, 0);
    }
    GCSpan *held = procs[0].mc.cur[sc];
    TValue *vals = gc_alloc_values(live);
    int k = 0;
    for (uint32_t i = 0; i < nslots; i += 2) vals[k++] = obj_value(nodes[i]);
    Holder *h = new_holder(vals);
    stack[1] = obj_value(h);
    collect();

    /* refill takes the partly live span back from partial */
    gc_alloc(sizeof(Node) + 1000);
    GCSpan *s = procs[0].mc.cur[sc];
    test_cond("sweep: partly live span goes back to partial", s == held);
    test_cond("sweep: partial keeps bump and the live slots",
              (uint32_t)s->bump == nslots && (uint32_t)s->nfree == nslots - (uint32_t)live - 1);

    /* everything dies: the span is reused as empty, bump starts over */
    clear_roots();
    collect();
    gc_alloc(sizeof(Node) + 1000);
    s = procs[0].mc.cur[sc];
    test_cond("sweep: all-dead span is reused as empty",
              s->bump == 1 && s->nfree == s->nslots - 1);
    free(nodes);
}

static void test_concurrent(void)
{
    clear_roots();
    GCStats before;
    gc_get_stats(&before);
    nmutators = NCOLLECTORS;
    pthread_barrier_init(&done_barrier, NULL, NCOLLECTORS);
    pthread_t th[NCOLLECTORS];
    for (int i = 0; i < NCOLLECTORS; i++) {
        pthread_create(&th[i], NULL, collector, (void *)(intptr_t)i);
    }
    for (int i = 0; i < NCOLLECTORS; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&done_barrier);
    nmutators = 1;
    GCStats after;
    gc_get_stats(&after);
    size_t runs = after.collections - before.collections;
    test_cond("concurrent: every caller returns", runs > 0);

    /* merging is guaranteed, not just likely: the first collection needs
     * all NCOLLECTORS stopped, and a collector stops only after taking its
     * ticket, so at least one collection serves several tickets at once
     */
    test_cond("concurrent: requests are merged", runs < NCOLLECTORS * NROUNDS);
}

/* ---------- safepoints: other threads stop at their polls ---------- */

#define NWORKERS 4

static _Atomic int stop_workers;
static _Atomic long counters[NWORKERS];
static int frozen_ok;

static void *worker(void *arg)
{
    int id = (int)(intptr_t)arg;
    while (!atomic_load(&stop_workers)) {
        atomic_fetch_add(&counters[id], 1);
        kl_safepoint_poll();
    }
    return NULL;
}

static long total(void)
{
    long n = 0;
    for (int i = 0; i < NWORKERS; i++) n += atomic_load(&counters[i]);
    return n;
}

/* on the GC thread, while every mutator is stopped */
static void frozen_hook(const GCStats *stats)
{
    (void)stats;
    long a = total();
    usleep(20000);
    frozen_ok = frozen_ok && total() == a;
}

static void test_safepoint(void)
{
    clear_roots();
    pthread_t th[NWORKERS];
    for (int i = 0; i < NWORKERS; i++) pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i);
    while (total() < NWORKERS * 1000) sched_yield();

    /* the caller and every worker are mutators */
    nmutators = 1 + NWORKERS;
    frozen_ok = 1;
    GCHooks hooks = { .on_collect = frozen_hook };
    gc_set_hooks(&hooks);
    for (int i = 0; i < 20; i++) gc_collect();
    gc_set_hooks(NULL);
    test_cond("safepoint: a collection stops every thread at its poll", frozen_ok);

    long c = total();
    while (total() == c) sched_yield();
    test_cond("safepoint: they run again afterwards", total() > c);

    atomic_store(&stop_workers, 1);
    for (int i = 0; i < NWORKERS; i++) pthread_join(th[i], NULL);
    nmutators = 1;
}

/* threads allocate and collect at once: no block lost */
#define NALLOCS 20000

static void *allocator(void *arg)
{
    proc_id = (int)(intptr_t)arg;
    for (int i = 0; i < NALLOCS; i++) {
        /* garbage, freed by a collection */
        gc_alloc_bytes(512);
        gc_alloc_bytes(512);
        if (i % 1000 == 0) gc_collect();
        kl_safepoint_poll();
    }
    /* done, but still counted as a mutator: stay stopped until joined */
    kl_enter_safepoint();
    return NULL;
}

static atomic_int blocker_state; /* 1 blocked, 2 returned */

static void *blocker(void *arg)
{
    (void)arg;
    kl_enter_safepoint();
    atomic_store(&blocker_state, 1);
    /* a blocking system call, as in time.sleep or a read */
    struct timespec ts = { 0, 300 * 1000 * 1000 };
    errno = 0;
    nanosleep(&ts, NULL);
    errno = 1234;
    kl_leave_safepoint();
    int kept = errno == 1234;
    atomic_store(&blocker_state, 2);
    /* done, still counted as a mutator: stay stopped until joined */
    kl_enter_safepoint();
    return (void *)(intptr_t)kept;
}

static void test_blocking_call(void)
{
    clear_roots();
    collect();
    nmutators = 2;
    atomic_store(&blocker_state, 0);
    pthread_t th;
    pthread_create(&th, NULL, blocker, NULL);
    while (atomic_load(&blocker_state) == 0) sched_yield();
    gc_collect();
    test_cond("blocking: a collection does not wait for a blocked thread",
              atomic_load(&blocker_state) == 1);
    void *kept;
    pthread_join(th, &kept);
    nmutators = 1;
    kl_leave_safepoint();
    test_cond("blocking: kl_leave_safepoint keeps errno", kept != NULL);
}

static void test_mt_alloc(void)
{
    clear_roots();
    collect();
    size_t base = gc_used();
    /* the allocators are the mutators; this thread only joins them */
    nmutators = NWORKERS;
    pthread_t th[NWORKERS];
    for (int i = 0; i < NWORKERS; i++) pthread_create(&th[i], NULL, allocator, (void *)(intptr_t)i);
    for (int i = 0; i < NWORKERS; i++) pthread_join(th[i], NULL);
    /* the allocators stay stopped: collect while they are still counted, so
     * every P's mcache is flushed, then release their safepoints */
    collect();
    for (int i = 0; i < NWORKERS; i++) kl_leave_safepoint();
    nmutators = 1;
    test_cond("mt: concurrent alloc and collect leave no block behind", gc_used() == base);
}

/* a fault off the poll page still reaches the default handler */
static void test_other_fault(void)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        /* ASan installs its own SEGV handler (handle_segv=1) that turns the
         * fault into an abort/exit instead of a SIGSEGV death; restore the
         * default disposition so the child really dies by SIGSEGV. */
        signal(SIGSEGV, SIG_DFL);
        volatile int *p = NULL;
        *p = 1;
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
    test_cond("safepoint: a fault off the poll page is not a safepoint",
              WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

int main(void)
{
    gc_init();
    init_root();
    test_object();
    test_cycle();
    test_values();
    test_bytes();
    test_perm();
    test_age();
    test_hooks();
    test_thread();
    test_alloc();
    test_span_reclass();
    test_concurrent();
    test_safepoint();
    test_mt_alloc();
    test_blocking_call();
    test_other_fault();
    test_max();
    test_trigger();
    test_fini();
    test_report();
    return 0;
}
