/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

/*
 * Unit tests for the P-local write barrier buffer module (gcwb.c, CMS v1
 * step 3). The production module is compiled straight into this test; no
 * gc.c, no simulated GC phase and no test-only hook in the collector. A fake
 * P is just a WBBuffer* slot. malloc is wrapped at link time (-Wl,--wrap) to
 * inject allocation failure without touching the production code.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "gcwb.h"
#include "testhelp.h"

/* ---- link-time malloc wrapper: fault injection + allocation counter ---- */
void *__real_malloc(size_t n);
static int fail_malloc;
static _Atomic size_t malloc_calls; /* concurrent producers allocate too */
void *__wrap_malloc(size_t n)
{
    if (fail_malloc) return NULL;
    atomic_fetch_add_explicit(&malloc_calls, 1, memory_order_relaxed);
    return __real_malloc(n);
}

#define PTR(v) ((void *)(uintptr_t)(v))
#define VAL(p) ((uintptr_t)(p))

static _Atomic int force_full;
static void reset_flag(void) { atomic_store_explicit(&force_full, 0, memory_order_relaxed); }

/* return every submitted buffer to the pool, then free the whole pool; the
 * caller returns its P-local buffer(s) first. Leaves nothing allocated. */
static void wb_teardown(WBQueue *q)
{
    WBBuffer *b;
    while ((b = gc_wb_take_filled(q))) gc_wb_return(q, b);
    gc_wb_queue_fini(q);
}

/* drain the filled queue into out, returning each buffer to the pool */
static uint32_t drain_filled(WBQueue *q, void **out, uint32_t cap, uint32_t *nbuf)
{
    uint32_t n = 0;
    WBBuffer *b;
    while ((b = gc_wb_take_filled(q))) {
        for (uint32_t i = 0; i < b->count; i++) {
            ASSERT(n < cap);
            out[n++] = b->entries[i];
        }
        gc_wb_return(q, b);
        if (nbuf) (*nbuf)++;
    }
    return n;
}

/* 255 / 256 / 257 appends: the boundary that submits and swaps */
static void test_boundaries(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc();
    test_cond("init: buffer starts empty", p0 && p0->count == 0);
    test_cond("init: filled queue empty", gc_wb_take_filled(&q) == NULL);
    test_cond("init: free pool empty", gc_wb_take_free(&q) == NULL);

    for (int i = 0; i < 255; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    test_cond("255 appends stay local", p0->count == 255);
    test_cond("255: nothing submitted", gc_wb_take_filled(&q) == NULL);

    gc_wb_push(&q, &p0, PTR(256), &force_full); /* fills to 256, still local */
    test_cond("256th fills the buffer", p0->count == 256);
    test_cond("256th: not submitted yet", gc_wb_take_filled(&q) == NULL);

    gc_wb_push(&q, &p0, PTR(257), &force_full); /* overflow: submit + swap */
    test_cond("257th: new buffer holds one", p0->count == 1 && p0->entries[0] == PTR(257));
    WBBuffer *full = gc_wb_take_filled(&q);
    test_cond("257th: old buffer submitted full", full && full->count == 256);
    test_cond("257th: old records intact",
        full->entries[0] == PTR(1) && full->entries[255] == PTR(256));
    test_cond("257th: queue drained", gc_wb_take_filled(&q) == NULL);
    test_cond("boundaries: no exhaustion", atomic_load(&force_full) == 0);

    gc_wb_return(&q, full);
    gc_wb_return(&q, p0);
    wb_teardown(&q);
}

/* several submits: every record consumed exactly once, none lost or dup */
static void test_no_loss_no_dup(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc();
    enum { N = 256 * 3 + 137 };
    for (int i = 0; i < N; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);

    void *out[N];
    uint32_t nbuf = 0;
    uint32_t n = drain_filled(&q, out, N, &nbuf);
    test_cond("multi: three full buffers submitted", nbuf == 3);
    test_cond("multi: partial remainder stays local", p0->count == 137);
    for (uint32_t i = 0; i < p0->count; i++) out[n++] = p0->entries[i];
    test_cond("multi: total record count", n == N);

    static char seen[N + 1];
    memset(seen, 0, sizeof(seen));
    int ok = 1;
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t v = VAL(out[i]);
        if (v < 1 || v > N || seen[v]) ok = 0;
        else seen[v] = 1;
    }
    for (int v = 1; v <= N; v++) if (!seen[v]) ok = 0;
    test_cond("multi: no loss, no duplicate", ok);

    gc_wb_return(&q, p0);
    wb_teardown(&q);
}

/* consumed buffers go back to the pool and are reused without malloc */
static void test_pool_reuse(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc();
    for (int i = 0; i < 256 * 3 + 1; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    void *out[256 * 3];
    drain_filled(&q, out, 256 * 3, NULL); /* 3 buffers -> pool */

    size_t before = atomic_load_explicit(&malloc_calls, memory_order_relaxed);
    for (int i = 0; i < 256 * 3; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    /* capture before any printf mallocs */
    int reused = (atomic_load_explicit(&malloc_calls, memory_order_relaxed) == before);
    test_cond("pool: replacements reuse pooled buffers", reused);

    gc_wb_return(&q, p0);
    wb_teardown(&q);
}

/* two Ps append independently; records never cross buffers */
static void test_multi_p(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc(), *p1 = gc_wb_alloc();
    for (int i = 0; i < 10; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    for (int i = 0; i < 10; i++) gc_wb_push(&q, &p1, PTR(101 + i), &force_full);
    test_cond("multi-P: p0 count", p0->count == 10);
    test_cond("multi-P: p1 count", p1->count == 10);
    test_cond("multi-P: p0 records", p0->entries[0] == PTR(1) && p0->entries[9] == PTR(10));
    test_cond("multi-P: p1 records", p1->entries[0] == PTR(101) && p1->entries[9] == PTR(110));
    test_cond("multi-P: nothing submitted", gc_wb_take_filled(&q) == NULL);
    gc_wb_return(&q, p0);
    gc_wb_return(&q, p1);
    wb_teardown(&q);
}

/* a G migrating between Ps: new records follow the current P, old stay put */
static void test_migration(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc(), *p1 = gc_wb_alloc();
    WBBuffer **cur = &p0;
    for (int i = 0; i < 10; i++) gc_wb_push(&q, cur, PTR(i + 1), &force_full);
    cur = &p1; /* the G migrated */
    for (int i = 0; i < 10; i++) gc_wb_push(&q, cur, PTR(101 + i), &force_full);

    test_cond("migration: old P keeps its records", p0->count == 10 && p0->entries[9] == PTR(10));
    test_cond("migration: new P keeps its records", p1->count == 10 && p1->entries[0] == PTR(101));
    /* STW collects each P's records in place; the buffers stay with their P */
    gc_wb_reset(p0);
    gc_wb_reset(p1);
    test_cond("migration: buffers stay with P, reset", p0 && p1 && p0->count == 0 && p1->count == 0);
    gc_wb_return(&q, p0);
    gc_wb_return(&q, p1);
    wb_teardown(&q);
}

/* STW collection: drain filled + every P partial, exactly once, reusable */
static void test_stw_drain(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc(), *p1 = gc_wb_alloc();
    for (int i = 0; i < 600; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    for (int i = 0; i < 300; i++) gc_wb_push(&q, &p1, PTR(1001 + i), &force_full);

    void *out[2048];
    uint32_t n = drain_filled(&q, out, 2048, NULL);
    /* consume each P's partial in place, then reset; the buffers stay with P */
    for (uint32_t i = 0; i < p0->count; i++) out[n++] = p0->entries[i];
    for (uint32_t i = 0; i < p1->count; i++) out[n++] = p1->entries[i];
    gc_wb_reset(p0);
    gc_wb_reset(p1);
    test_cond("stw: total consumed", n == 900);

    static char seen[1301];
    memset(seen, 0, sizeof(seen));
    int ok = 1;
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t v = VAL(out[i]);
        if (v > 1300 || seen[v]) ok = 0;
        else seen[v] = 1;
    }
    for (int v = 1; v <= 600; v++) if (!seen[v]) ok = 0;
    for (int v = 1001; v <= 1300; v++) if (!seen[v]) ok = 0;
    for (int v = 601; v <= 1000; v++) if (seen[v]) ok = 0;
    test_cond("stw: exactly once across queue and partials", ok);
    test_cond("stw: buffers kept with P and reset", p0 && p1 && p0->count == 0 && p1->count == 0);

    /* the same buffers are reusable right away, no detach / reinstall */
    gc_wb_push(&q, &p0, PTR(2001), &force_full);
    test_cond("stw: buffer reusable after drain", p0->count == 1 && p0->entries[0] == PTR(2001));
    gc_wb_reset(p0);

    test_cond("stw: repeat drain empty", gc_wb_take_filled(&q) == NULL);
    test_cond("stw: repeat local drain empty", p0->count == 0 && p1->count == 0);
    gc_wb_return(&q, p0);
    gc_wb_return(&q, p1);
    wb_teardown(&q);
}

/* malloc failure on overflow: force_full, keep the old buffer, never drop */
static void test_malloc_fail(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc();
    for (int i = 0; i < 256; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    test_cond("fail: buffer full before injection", p0->count == 256);
    test_cond("fail: pool empty", gc_wb_take_free(&q) == NULL);

    fail_malloc = 1;
    gc_wb_push(&q, &p0, PTR(257), &force_full); /* take_free NULL, alloc NULL */
    fail_malloc = 0;
    test_cond("fail: force_full set", atomic_load(&force_full) == 1);
    test_cond("fail: old buffer kept full", p0->count == 256);
    test_cond("fail: nothing submitted", gc_wb_take_filled(&q) == NULL);
    test_cond("fail: last record not overwritten", p0->entries[255] == PTR(256));

    for (int i = 0; i < 100; i++) gc_wb_push(&q, &p0, PTR(1001 + i), &force_full);
    test_cond("fail: writes after exhaustion do not append", p0->count == 256);
    test_cond("fail: no overflow of entries", p0->entries[255] == PTR(256));

    gc_wb_return(&q, p0);
    wb_teardown(&q);
    test_cond("fail: force_full survives cleanup", atomic_load(&force_full) == 1);
}

/* force_full is global and monotonic: a FULL P stops appending, but a P whose
 * buffer is not yet full keeps appending locally (the fast path never reads
 * the flag). Real stores always complete; over-recording is conservative. */
static void test_force_full_multi_p(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    WBBuffer *p0 = gc_wb_alloc(), *p1 = gc_wb_alloc();
    for (int i = 0; i < 256; i++) gc_wb_push(&q, &p0, PTR(i + 1), &force_full);
    for (int i = 0; i < 10; i++) gc_wb_push(&q, &p1, PTR(1001 + i), &force_full);

    fail_malloc = 1;
    gc_wb_push(&q, &p0, PTR(257), &force_full); /* p0 full, replacement fails */
    fail_malloc = 0;
    test_cond("ff-multi: force_full set", atomic_load(&force_full) == 1);
    test_cond("ff-multi: full P keeps its buffer", p0->count == 256);

    gc_wb_push(&q, &p0, PTR(9999), &force_full);
    test_cond("ff-multi: full P stops appending", p0->count == 256);
    gc_wb_push(&q, &p1, PTR(2001), &force_full);
    test_cond("ff-multi: partial P still appends (fast path)", p1->count == 11);
    test_cond("ff-multi: nothing submitted", gc_wb_take_filled(&q) == NULL);

    gc_wb_return(&q, p0);
    gc_wb_return(&q, p1);
    wb_teardown(&q);
    test_cond("ff-multi: force_full survives cleanup", atomic_load(&force_full) == 1);
}

/* concurrent producers submit while a consumer drains: no loss, no dup.
 * A single consumer owns seen[]/consumed/dup_or_bad (plain, no atomics); the
 * main thread reads them only after pthread_join (happens-before). */
enum { NT = 4, PER = 20000 };
static char seen[NT * PER + 1];
static uint32_t consumed;
static int dup_or_bad;
static _Atomic int producers_done;

struct prod_arg {
    WBQueue *q;
    int tid;
};

static void *producer(void *arg)
{
    struct prod_arg *a = arg;
    WBBuffer *pbuf = gc_wb_alloc();
    for (int i = 0; i < PER; i++) {
        gc_wb_push(a->q, &pbuf, PTR(a->tid * PER + i + 1), &force_full);
    }
    gc_wb_submit(a->q, pbuf); /* hand the final partial to the consumer */
    atomic_fetch_add_explicit(&producers_done, 1, memory_order_release);
    return NULL;
}

/* consume one buffer: mark every record, flag duplicates / out-of-range */
static void consume_buf(WBQueue *q, WBBuffer *b)
{
    for (uint32_t i = 0; i < b->count; i++) {
        uintptr_t v = VAL(b->entries[i]);
        if (v < 1 || v > NT * PER || seen[v]) dup_or_bad = 1;
        else seen[v] = 1;
        consumed++;
    }
    gc_wb_return(q, b);
}

static void *consumer(void *arg)
{
    WBQueue *q = arg;
    for (;;) {
        WBBuffer *b;
        while ((b = gc_wb_take_filled(q))) consume_buf(q, b);
        if (atomic_load_explicit(&producers_done, memory_order_acquire) == NT) {
            /* every producer submitted its final buffer before the release
             * increment above; drain once more so a buffer submitted between
             * the last empty poll and the flag check is not missed, then stop */
            while ((b = gc_wb_take_filled(q))) consume_buf(q, b);
            break;
        }
        sched_yield();
    }
    return NULL;
}

static void test_concurrent(void)
{
    WBQueue q;
    gc_wb_queue_init(&q);
    reset_flag();
    memset(seen, 0, sizeof(seen));
    consumed = 0;
    dup_or_bad = 0;
    atomic_store(&producers_done, 0);

    pthread_t cons, th[NT];
    struct prod_arg args[NT];
    pthread_create(&cons, NULL, consumer, &q);
    for (int t = 0; t < NT; t++) {
        args[t].q = &q;
        args[t].tid = t;
        pthread_create(&th[t], NULL, producer, &args[t]);
    }
    for (int t = 0; t < NT; t++) pthread_join(th[t], NULL);
    pthread_join(cons, NULL);

    int all = 1;
    for (int v = 1; v <= NT * PER; v++) if (!seen[v]) all = 0;
    test_cond("concurrent: every record consumed exactly once",
        consumed == NT * PER && all && !dup_or_bad);
    test_cond("concurrent: no exhaustion", atomic_load(&force_full) == 0);
    wb_teardown(&q);
}

int main(void)
{
    test_boundaries();
    test_no_loss_no_dup();
    test_pool_reuse();
    test_multi_p();
    test_migration();
    test_stw_drain();
    test_malloc_fail();
    test_force_full_multi_p();
    test_concurrent();
    test_report();
    return 0;
}