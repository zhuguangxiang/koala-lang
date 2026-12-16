/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Independent STW VERIFY (CMS v1 step 4, docs/koala_gc_cms_v1.md §5.1.6).
 * VERIFY is test-only: the local gcverify.c white-box includes gc.c and
 * interposes the MARK/VERIFY split, so production gc.c carries no VERIFY
 * code. Graphs and color states are built by hand and gc_verify() is called
 * directly. Death cases fork a child and expect SIGABRT (panic); they run in
 * every build, so Release detection is covered.
 */

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "gc.h"
#include "gcverify.h"
#include "co/co.h"
#include "testhelp.h"

/* ---- minimal harness, mirrored from test_gc.c ---- */

typedef struct _Node {
    OBJECT_HEAD
    Object *left;
    Object *right;
} Node;

static void node_mark(Object *self)
{
    Node *n = (Node *)self;
    gc_mark(n->left);
    gc_mark(n->right);
}

/* gc_mark_value skips type objects; gc.c references type_type */
TypeObject type_type;

static TypeObject node_type = {
    .name = "Node",
    ._mark = node_mark,
};

typedef struct _Holder {
    OBJECT_HEAD
    void *block;
} Holder;

static void holder_mark(Object *self) { gc_mark(((Holder *)self)->block); }

static TypeObject holder_type = {
    .name = "Holder",
    ._mark = holder_mark,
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

#define NR_SLOTS 8
static TValue stack[NR_SLOTS];

static void root_mark(Object *self)
{
    KoalaState *ks = (KoalaState *)self;
    /* production gc_mark_stack marks internally (same TU as gc.c), bypassing
     * the test-side split: route to the VERIFY mirror while VERIFY is active */
    if (gc_verify_active()) {
        gc_verify_scan_stack(ks);
        return;
    }
    gc_mark_stack(ks);
}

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

int kl_p_count(void) { return 1; }
Processor *kl_p_at(int id) { return &procs[id]; }

static List all_g;
static KoalaState *root_ks;

void kl_p_mark(void (*mark)(void *))
{
    KoalaState *ks;
    list_foreach(ks, task.all_link, &all_g) mark(ks);
}

static void init_root(void)
{
    /* a forked child inherits the parent's stack slots, which point into the
     * parent's heap: the fresh root G must start with an empty stack window */
    memset(stack, 0, sizeof(stack));
    for (int i = 0; i < MAX_PROCS; i++) gc_mcache_init(&procs[i].mc, i);
    init_list(&all_g);
    KoalaState *ks = gc_alloc(sizeof(KoalaState));
    INIT_OBJECT_HEAD(ks, &root_type, 0);
    ks->stack_base = stack;
    ks->stack_top = stack + NR_SLOTS;
    list_push_back(&all_g, &ks->task.all_link);
    tls.current = ks;
    root_ks = ks;
}

static void clear_roots(void) { memset(stack, 0, sizeof(stack)); }

static Node *new_node(void)
{
    Node *n = gc_alloc(sizeof(Node));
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

/* ---- test-side mirror of the private 16-byte GCHeader (layout frozen by
 * gc.c's _Static_assert). Used only to construct/inspect color states; the
 * production code never exposes a setter. ---- */
typedef struct _TestHdr {
    uint32_t size;
    uint8_t color, kind, age, flags;
    uint64_t reserved;
} TestHdr;
_Static_assert(sizeof(TestHdr) == 16, "TestHdr must mirror GCHeader");

#define THDR(ptr) ((TestHdr *)(ptr) - 1)
#define COLOR_WHITE 1
#define COLOR_GRAY  2
#define COLOR_BLACK 3

static void set_color(void *p, int c) { THDR(p)->color = (uint8_t)c; }
static int get_color(void *p) { return THDR(p)->color; }

/* paint the whole reachable graph black (test-side, dedup via the color it
 * writes); perm/root blocks are left untouched */
static void paint_black(void *p)
{
    if (!p) return;
    TestHdr *h = THDR(p);
    if (h->age == 255) return;
    if (h->color == COLOR_BLACK) return;
    h->color = COLOR_BLACK;
    if (h->kind == GC_KIND_OBJECT) {
        Object *o = p;
        if (OB_TYPE(o) == &node_type) {
            Node *n = p;
            paint_black(n->left);
            paint_black(n->right);
        } else if (OB_TYPE(o) == &holder_type) {
            paint_black(((Holder *)p)->block);
        } else if (OB_TYPE(o) == &root_type) {
            KoalaState *ks = p;
            for (TValue *v = ks->stack_base; v < ks->stack_top; v++)
                if (is_ref(v)) paint_black(v->obj);
        }
    } else if (h->kind == GC_KIND_VALUES) {
        int n = h->size / sizeof(TValue);
        TValue *vals = p;
        for (int i = 0; i < n; i++)
            if (is_ref(&vals[i])) paint_black(vals[i].obj);
    }
}

/* color snapshot to prove VERIFY changes no color */
static void *snap_ptr[64];
static int snap_val[64];
static int snap_n;

static void snapshot(void *p)
{
    snap_ptr[snap_n] = p;
    snap_val[snap_n] = get_color(p);
    snap_n++;
}

static int colors_unchanged(void)
{
    for (int i = 0; i < snap_n; i++)
        if (get_color(snap_ptr[i]) != snap_val[i]) return 0;
    return 1;
}

static void reset_heap(void)
{
    clear_roots();
    gc_collect();
    snap_n = 0;
}

static void white(void *p)
{
    if (p) set_color(p, COLOR_WHITE);
}

/* ---- link-time malloc/realloc fault injection (no test-only hook in
 * production): malloc covers the initial allocations and the visited-set
 * growth, realloc covers the work-queue growth ---- */
void *__real_malloc(size_t n);
void *__real_realloc(void *p, size_t n);
static int fail_malloc;
static int fail_realloc;
void *__wrap_malloc(size_t n)
{
    if (fail_malloc) return NULL;
    return __real_malloc(n);
}
void *__wrap_realloc(void *p, size_t n)
{
    if (fail_realloc) return NULL;
    return __real_realloc(p, n);
}

/* ---- death cases: a child builds the scenario and must panic (SIGABRT)
 * with the expected diagnostic, so an unrelated abort cannot pass ---- */
static int death_msg_matched;
static int run_verify_death(void (*build)(void), const char *expect)
{
    fflush(stdout);
    fflush(stderr);
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        /* no core dump for the expected SIGABRT: keeps death cases fast on
         * systems whose core_pattern pipes every crash into a slow handler */
        prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
        close(fds[0]);
        dup2(fds[1], STDERR_FILENO); /* capture the panic diagnostic */
        close(fds[1]);
        freopen("/dev/null", "w", stdout);
        gc_init();
        gc_ready();
        init_root(); /* resets the fork-inherited mcaches, builds the root G */
        build();
        gc_verify(NULL);
        _exit(0); /* reaching here means VERIFY failed to detect the bug */
    }
    close(fds[1]);
    int status;
    waitpid(pid, &status, 0);
    /* the diagnostic is bounded (chain capped at 64 lines), so it fits the
     * pipe buffer and the child never blocks on write before aborting */
    char buf[4096];
    ssize_t n = read(fds[0], buf, sizeof(buf) - 1);
    close(fds[0]);
    if (n < 0) n = 0;
    buf[n] = '\0';
    death_msg_matched = strstr(buf, expect) != NULL;
    return status;
}

static int aborted(int status) { return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT; }

/* ---- pass cases ---- */

static void test_all_black(void)
{
    reset_heap();
    Node *a = new_node(), *b = new_node(), *c = new_node();
    a->left = (Object *)b;
    b->left = (Object *)c;
    stack[0] = obj_value(a);
    paint_black(root_ks);
    snapshot(root_ks);
    snapshot(a);
    snapshot(b);
    snapshot(c);
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: all-black reachable graph passes", st.reachable == 4 && st.floating == 0);
    test_cond("verify: colors unchanged", colors_unchanged());
    white(root_ks);
    white(a);
    white(b);
    white(c);
}

static void test_floating(void)
{
    reset_heap();
    Node *a = new_node(), *b = new_node();
    a->left = (Object *)b;
    Node *d = new_node(); /* unrooted */
    stack[0] = obj_value(a);
    paint_black(root_ks); /* G, a, b black */
    set_color(d, COLOR_BLACK); /* floating black */
    snapshot(root_ks);
    snapshot(a);
    snapshot(b);
    snapshot(d);
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: unreachable black is floating garbage", st.reachable == 3 && st.floating == 1);
    test_cond("verify: floating block kept, colors unchanged",
              colors_unchanged() && get_color(d) == COLOR_BLACK);

    /* gray_dq non-pollution: simulate the sweep that follows VERIFY in a real
     * cycle (reset white), drop the root and collect. A polluted gray_dq would
     * resurrect a/b during gc_scan and the freed count would drop below 3. */
    white(root_ks);
    white(a);
    white(b);
    white(d);
    clear_roots();
    size_t freed = gc_collect();
    test_cond("verify: gray_dq not polluted (collect frees all 3)", freed == 3);
}

static void test_cycle(void)
{
    reset_heap();
    Node *a = new_node(), *b = new_node();
    a->left = (Object *)b;
    b->left = (Object *)a;
    a->right = (Object *)a;
    stack[0] = obj_value(a);
    paint_black(root_ks);
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: rooted black cycle passes", st.reachable == 3 && st.floating == 0);
    white(root_ks);
    white(a);
    white(b);
}

static void test_values_bytes(void)
{
    reset_heap();
    TValue *vals = gc_alloc_values(4);
    Node *x = new_node(), *y = new_node();
    vals[0] = obj_value(x);
    vals[2] = obj_value(y);
    char *bytes = gc_alloc_bytes(1000);
    memset(bytes, 0xff, 1000); /* garbage bytes must not be read as references */
    Holder *h = new_holder(vals);
    Holder *hb = new_holder(bytes);
    stack[0] = obj_value(h);
    stack[1] = obj_value(hb);
    paint_black(root_ks);
    GCVerifyStats st;
    gc_verify(&st);
    /* G, h, vals, x, y, hb, bytes */
    test_cond("verify: VALUES whole block + BYTES leaf pass", st.reachable == 7 && st.floating == 0);
    white(root_ks);
    white(h);
    white(vals);
    white(x);
    white(y);
    white(hb);
    white(bytes);
}

static void test_large(void)
{
    reset_heap();
    /* 400 TValues = 6400 bytes > GC_SMALL_MAX: takes the large-block path */
    TValue *vals = gc_alloc_values(400);
    Node *x = new_node();
    vals[399] = obj_value(x); /* last slot: the whole-block walk must reach it */
    Holder *h = new_holder(vals);
    stack[0] = obj_value(h);
    paint_black(root_ks);
    GCVerifyStats st;
    gc_verify(&st);
    /* G, h, vals, x */
    test_cond("verify: large VALUES last-slot child reached", st.reachable == 4 && st.floating == 0);
    white(root_ks);
    white(h);
    white(vals);
    white(x);
}

static void test_root_list(void)
{
    reset_heap();
    RootBox *box = gc_alloc_perm(sizeof(RootBox), 1); /* perm root, on root_list */
    INIT_OBJECT_HEAD(box, &rootbox_type, 0);
    Node *a = new_node();
    box->child = (Object *)a;
    set_color(a, COLOR_BLACK);
    set_color(root_ks, COLOR_BLACK);
    GCVerifyStats st;
    gc_verify(&st);
    /* the perm root is excluded; G and the force-scanned child are reachable */
    test_cond("verify: root_list force-scans child regardless of root color",
              st.reachable == 2 && st.floating == 0);
    box->child = NULL; /* do not dangle into later cases */
    white(root_ks);
    white(a);
}

static void test_free_slots(void)
{
    reset_heap();
    for (int i = 0; i < 50; i++) new_node(); /* garbage */
    gc_collect(); /* frees them, leaving FREE (color 0) slots in the spans */
    Node *a = new_node(); /* reuses a freed slot */
    stack[0] = obj_value(a);
    paint_black(root_ks);
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: FREE slots skipped, bump prefix audited", st.reachable == 2 && st.floating == 0);
    white(root_ks);
    white(a);
}

static void test_deep(void)
{
    reset_heap();
    enum { N = 50000 };
    Node *head = new_node();
    stack[0] = obj_value(head); /* root early so mid-build collects keep the chain */
    Node *cur = head;
    for (int i = 1; i < N; i++) {
        Node *n = new_node();
        cur->left = (Object *)n;
        cur = n;
    }
    /* paint iteratively: a recursive painter would overflow on a 50000 chain */
    set_color(root_ks, COLOR_BLACK);
    for (Node *n = head; n; n = (Node *)n->left) set_color(n, COLOR_BLACK);
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: deep chain walked iteratively", st.reachable == N + 1 && st.floating == 0);
    set_color(root_ks, COLOR_WHITE);
    for (Node *n = head; n; n = (Node *)n->left) set_color(n, COLOR_WHITE);
}

static void test_perm_direct(void)
{
    reset_heap();
    /* ordinary perm (not a root): a _mark references it directly, bypassing
     * gc_ref_obj's perm filter — VERIFY must keep the no-scan semantics */
    Node *p = gc_alloc_perm(sizeof(Node), 0);
    INIT_OBJECT_HEAD(p, &node_type, 0);
    Node *c = new_node(); /* WHITE child: scanning p would wrongly reach it */
    p->left = (Object *)c;
    Node *a = new_node();
    a->left = (Object *)p;
    stack[0] = obj_value(a);
    paint_black(root_ks); /* perm p and its white child c are left untouched */
    GCVerifyStats st;
    gc_verify(&st);
    test_cond("verify: ordinary perm not scanned, white child not reached",
              st.reachable == 2 && st.floating == 0 && get_color(c) == COLOR_WHITE);
    p->left = NULL; /* do not dangle into later cases */
    white(root_ks);
    white(a);
}

static void test_wide(void)
{
    reset_heap();
    /* a star of 2000 children: the LIFO queue holds >1024 pending blocks and
     * the visited hash passes the 0.7 load, forcing both growth paths */
    enum { N = 2000 };
    TValue *vals = gc_alloc_values(N);
    Holder *h = new_holder(vals);
    stack[0] = obj_value(h); /* root early so mid-build collects keep vals */
    for (int i = 0; i < N; i++) vals[i] = obj_value(new_node());
    paint_black(root_ks);
    GCVerifyStats st;
    gc_verify(&st);
    /* G, h, vals, N children */
    test_cond("verify: wide star grows queue and visited set",
              st.reachable == N + 3 && st.floating == 0);
    white(root_ks);
    white(h);
    white(vals);
    for (int i = 0; i < N; i++) white(vals[i].obj);
}

/* ---- death scenarios (built in a forked child) ---- */

static void build_white(void)
{
    Node *a = new_node(), *b = new_node();
    a->left = (Object *)b;
    stack[0] = obj_value(a);
    set_color(root_ks, COLOR_BLACK);
    set_color(a, COLOR_BLACK);
    /* b stays WHITE but is reachable: a missed mark */
}

static void build_gray(void)
{
    Node *a = new_node();
    stack[0] = obj_value(a);
    set_color(root_ks, COLOR_BLACK);
    set_color(a, COLOR_GRAY); /* gray residue */
}

static void build_free_ref(void)
{
    Node *a = new_node();
    Node *b = new_node();
    stack[0] = obj_value(a);
    gc_collect(); /* a survives (rooted), b is freed (unrooted, a->left NULL) */
    a->left = (Object *)b; /* dangling: b is now a FREE slot */
    set_color(root_ks, COLOR_BLACK);
    set_color(a, COLOR_BLACK);
}

static void build_values_miss(void)
{
    TValue *vals = gc_alloc_values(400); /* large block */
    Node *x = new_node();
    vals[399] = obj_value(x);
    Holder *h = new_holder(vals);
    stack[0] = obj_value(h);
    set_color(root_ks, COLOR_BLACK);
    set_color(h, COLOR_BLACK);
    set_color(vals, COLOR_BLACK);
    /* x stays WHITE: an internal VALUES miss only the whole-block walk catches */
}

static void build_root_white(void)
{
    RootBox *box = gc_alloc_perm(sizeof(RootBox), 1);
    INIT_OBJECT_HEAD(box, &rootbox_type, 0);
    Node *a = new_node();
    box->child = (Object *)a; /* WHITE child of a perm root */
    set_color(root_ks, COLOR_BLACK);
}

static void build_oom(void)
{
    Node *a = new_node();
    stack[0] = obj_value(a);
    set_color(root_ks, COLOR_BLACK);
    set_color(a, COLOR_BLACK);
    fail_malloc = 1; /* the next malloc (gc_verify_new) fails -> panic */
}

static void build_gray_unreach(void)
{
    Node *d = new_node(); /* unrooted: the walk never reaches it */
    set_color(root_ks, COLOR_BLACK);
    set_color(d, COLOR_GRAY); /* gray residue only the whole-heap audit sees */
}

static void build_grow_oom(void)
{
    /* star wide enough to grow the LIFO queue (1024 -> 2048): the visited
     * hash grows via malloc first, then the queue's realloc fails */
    enum { N = 2000 };
    TValue *vals = gc_alloc_values(N);
    Holder *h = new_holder(vals);
    stack[0] = obj_value(h); /* root early so mid-build collects keep vals */
    for (int i = 0; i < N; i++) vals[i] = obj_value(new_node());
    set_color(root_ks, COLOR_BLACK);
    set_color(h, COLOR_BLACK);
    set_color(vals, COLOR_BLACK);
    for (int i = 0; i < N; i++) set_color(vals[i].obj, COLOR_BLACK);
    fail_realloc = 1; /* gc_verify_new uses malloc only; the queue growth fails */
}

int main(void)
{
    gc_init();
    init_root();
    gc_ready();

    test_all_black();
    test_floating();
    test_cycle();
    test_values_bytes();
    test_large();
    test_root_list();
    test_free_slots();
    test_deep();
    test_perm_direct();
    test_wide();

    int st;
    st = run_verify_death(build_white, "reachable white block (missed mark)");
    test_cond("verify: reachable white panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_gray, "gray residue (closure incomplete)");
    test_cond("verify: gray residue panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_gray_unreach, "gray residue (closure incomplete)");
    test_cond("verify: unreachable gray caught by audit", aborted(st) && death_msg_matched);
    st = run_verify_death(build_free_ref, "dangling reference to FREE slot");
    test_cond("verify: FREE reference panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_values_miss, "reachable white block (missed mark)");
    test_cond("verify: VALUES internal miss panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_root_white, "reachable white block (missed mark)");
    test_cond("verify: root_list white child panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_oom, "gc verify: out of memory");
    test_cond("verify: resource exhaustion panics", aborted(st) && death_msg_matched);
    st = run_verify_death(build_grow_oom, "gc verify: out of memory");
    test_cond("verify: queue growth exhaustion panics", aborted(st) && death_msg_matched);

    gc_fini();
    test_report();
    return 0;
}