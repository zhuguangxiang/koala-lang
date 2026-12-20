/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "debug.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "abstract.h"
#include "excobj.h"
#include "gc.h"
#include "listobj.h"
#include "modobj.h"
#include "safepoint.h"
#include "shadowstack.h"

#ifdef __cplusplus
extern "C" {
#endif

int kl_debug_on;

/* debugger state machine (docs/koala_debug.md §4.3) */
enum {
    DBG_INIT,    /* waiting for the first instruction of main */
    DBG_RUNNING, /* execution continues */
    DBG_STOPPED, /* one G owns the (kldb) prompt */
};

/*
 * per-G single-step request, armed by n/s/finish at a stop and consumed by
 * the dispatch hook. Keyed by G so concurrent Gs never share a request; no
 * entry means no pending step. file is an atom (permanent), no GC marking
 * needed.
 */
typedef struct _DbgStepReq {
    KoalaState *ks;
    int mode; /* STEP_* below */
    int depth;
    uint32_t line;
    char *file;
} DbgStepReq;

/*
 * All debugger state lives here, not in the VM structs: ModuleObject and
 * KoalaState stay debugger-free. One global context for v1.
 */
typedef struct _DebugContext {
    int state;

    /*
     * Reentrancy guard (step 6): 'p' evaluates koala code (a fmt method),
     * which re-enters the interpreter and the dispatch hook. Only the
     * evaluating thread fast-returns (issue 169): the stopped G already holds
     * lock, and if the evaluated code yields, another G may run on the same
     * thread and must not block on a lock its own thread holds. Gs on other
     * threads fall through and block on lock, so the program stays frozen
     * during evaluation too. Plain (non-atomic) fields suffice: a stale read
     * on another thread only causes an extra lock acquisition (which blocks
     * or passes correctly), never a wrong fast-return, because eval_tid never
     * equals another thread's tid.
     */
    int in_eval;
    pthread_t eval_tid;

    /*
     * v1: one global lock (§4.4). The stopped G holds it across the whole
     * command loop, so any other G reaching the hook blocks until the owner
     * continues. The hook takes it at every insn (debug profile only).
     */
    pthread_mutex_t lock;

    Vector bps; /* Breakpoint records, the breakpoint source of truth */
    int bps_ready;
    int bp_next; /* stable 1-based numbers, never reused (pdb style) */

    Vector steps; /* DbgStepReq, looked up by ks */
    int steps_ready;

    /*
     * G death notifications from the GC (kl_debug_g_free). The GC must never
     * block on lock: the stopped G holds it across the interactive prompt,
     * and 'p' evaluation may collect on the lock-holding thread itself. So
     * freed Gs are queued under dead_lock (short critical sections only) and
     * pruned by the next hook entry. Lock order: lock -> dead_lock.
     */
    pthread_mutex_t dead_lock;
    Vector dead_gs; /* KoalaState * of collected Gs */
    int dead_ready;

    /*
     * last command, remembered across stops so an empty line repeats it
     * (pdb style); v1 has a single prompt owner, so one buffer suffices
     */
    char last_cmd[256];

    /*
     * kldb v2 (§10): the Koala on_stop callback, rooted by a perm GC root
     * object (cb_root). NULL root means no callback registered: the v1 C
     * command loop stays as the fallback.
     */
    struct _DbgCbRoot *cb_root;

    /*
     * the stopped G and frame while the Koala callback runs; the kl_dbg_*
     * primitives resolve frame indices against stop_cf. in_prompt gates
     * them: outside a stop they are no-ops.
     */
    KoalaState *stop_ks;
    CallFrame *stop_cf;
    int in_prompt;

    /*
     * yield guard (§10.4): the G running the command loop must never yield
     * (a yield would let another G run on this thread through the in_eval
     * fast-return, breaking stop-the-world). eval_ks names the evaluating G;
     * the hook flags any other G reaching it on the same thread during the
     * prompt, and the prompt falls back to the C loop.
     */
    KoalaState *eval_ks;
    int yield_bad;
} DebugContext;

static DebugContext dbg = {
    .state = DBG_INIT,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .bp_next = 1,
    .dead_lock = PTHREAD_MUTEX_INITIALIZER,
};

/*
 * the pc of main's first statement: the first lineinfo inside its pc range.
 * The entry pc itself may be a prologue without lineinfo, and a module-wide
 * find_lineinfo there would leak into the previous function's last line.
 */
static uint32_t dbg_first_stmt_pc(ModuleObject *m, CodeObject *co)
{
    uint32_t start = co->start_pc;
    uint32_t end = start + co->num_insns;

    LineInfo *items = VECTOR_ITEMS(&m->lineinfos, LineInfo);
    int n = vector_size(&m->lineinfos);
    for (int i = 0; i < n; i++) {
        if (items[i].pc >= start && items[i].pc < end) return items[i].pc;
    }

    return start;
}

/*
 * a set breakpoint: the record is the single source of truth, scanned under
 * dbg.lock by the dispatch hook; it carries the display info and a stable
 * 1-based number (pdb style, numbers are never reused)
 */
typedef struct _Breakpoint {
    int num;
    Object *module;
    uint32_t pc;
    char *filename; /* atom, resolved at set time */
    uint32_t lineno;
    char *funcname; /* atom of the innermost CodeObject containing pc */
    int hits;
    int enabled;   /* 0: a disabled breakpoint is invisible to the hook */
    int ignore;    /* remaining hits to skip before stopping again */
    int temporary; /* 1: a tbreak, removed after its first hit */
} Breakpoint;

/*
 * file name match: full path equal, or the argument is a '/'-separated suffix
 * (b foo.kl:12 matches /path/to/foo.kl)
 */
static int dbg_file_match(const char *path, const char *name)
{
    if (!strcmp(path, name)) return 1;

    size_t plen = strlen(path);
    size_t nlen = strlen(name);
    if (plen > nlen && path[plen - nlen - 1] == '/' && !strcmp(path + plen - nlen, name)) {
        return 1;
    }

    return 0;
}

/*
 * first pc whose lineinfo matches file + line, -1 when none. lineinfos is
 * ordered by pc, so the first match is the first statement of the line
 */
/* file NULL: any source file of the module (the 'b <module>:<line>' form) */
static int dbg_find_line_pc(ModuleObject *m, const char *file, uint32_t line)
{
    LineInfo *items = VECTOR_ITEMS(&m->lineinfos, LineInfo);
    int n = vector_size(&m->lineinfos);
    for (int i = 0; i < n; i++) {
        if (items[i].lineno != line) continue;
        if (!file || dbg_file_match(items[i].filename, file)) {
            return (int)items[i].pc;
        }
    }

    return -1;
}

/*
 * innermost CodeObject whose pc range contains pc (ranges nest for local
 * functions); NULL when none. Only the module's own functions are scanned:
 * imported entries (index >= num_funcs) carry pcs in their own code space
 */
static CodeObject *dbg_code_at_pc(ModuleObject *m, uint32_t pc)
{
    Object **funcs = VECTOR_ITEMS(&m->funcs, Object *);
    int n = m->num_funcs;
    CodeObject *best = NULL;
    for (int i = 0; i < n; i++) {
        if (!IS_CODE(funcs[i])) continue;

        CodeObject *co = (CodeObject *)funcs[i];
        if (pc < (uint32_t)co->start_pc || pc >= (uint32_t)co->start_pc + (uint32_t)co->num_insns)
            continue;

        if (!best || co->num_insns < best->num_insns) best = co;
    }

    return best;
}

/*
 * the display form of a function name: the mangled 'Class$method' reads
 * as the natural 'Class.method', the same form the 'b' command accepts.
 * '$' and '.' are both one byte, so the copy keeps the length; an
 * overlong name is truncated to the buffer.
 */
static const char *dbg_func_display(const char *name, char *buf, size_t size)
{
    size_t n = strlen(name);
    if (n >= size) n = size - 1;

    for (size_t i = 0; i < n; i++) {
        if (name[i] == '$') {
            buf[i] = '.';
        } else {
            buf[i] = name[i];
        }
    }
    buf[n] = '\0';

    return buf;
}

/*
 * register a breakpoint at pc (already resolved); one record per pc.
 * temporary: a tbreak, removed after its first hit.
 */
static void dbg_add_bp(ModuleObject *m, uint32_t pc, int temporary)
{
    if (!dbg.bps_ready) {
        vector_init(&dbg.bps, sizeof(Breakpoint));
        dbg.bps_ready = 1;
    }

    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        if (bps[i].module == (Object *)m && bps[i].pc == pc) {
            char namebuf[512];
            printf("breakpoint %d already at %s:%u in %s()\n", bps[i].num, bps[i].filename,
                   bps[i].lineno, dbg_func_display(bps[i].funcname, namebuf, sizeof(namebuf)));
            return;
        }
    }

    Breakpoint bp;
    bp.num = dbg.bp_next++;
    bp.module = (Object *)m;
    bp.pc = pc;
    bp.hits = 0;
    bp.enabled = 1;
    bp.ignore = 0;
    bp.temporary = temporary;

    CodeObject *co = dbg_code_at_pc(m, pc);

    /*
     * a pc whose function carries no lineinfo of its own (dbg_first_stmt_pc
     * fell back to the entry pc) must not borrow the previous function's
     * line: only trust a lineinfo inside the owning code object
     */
    LineInfo *li = find_lineinfo(&m->lineinfos, pc);
    if (li && co && (int)li->pc < co->start_pc) {
        li = NULL;
    }

    if (li) {
        bp.filename = li->filename;
        bp.lineno = li->lineno;
    } else {
        bp.filename = "?";
        bp.lineno = 0;
    }

    if (co) {
        bp.funcname = co->name;
    } else {
        bp.funcname = "?";
    }

    vector_push_back(&dbg.bps, &bp);

    char namebuf[512];
    const char *kind = "breakpoint";
    if (temporary) {
        kind = "temporary breakpoint";
    }
    printf("%s %d at %s:%u in %s()\n", kind, bp.num, bp.filename, bp.lineno,
           dbg_func_display(bp.funcname, namebuf, sizeof(namebuf)));
}

/* the breakpoint record at (m, pc), NULL when none; called under dbg.lock */
static Breakpoint *dbg_bp_at(ModuleObject *m, uint32_t pc)
{
    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        if (bps[i].module == (Object *)m && bps[i].pc == pc) return &bps[i];
    }

    return NULL;
}

/*
 * single-step modes (step 5): the request lives in dbg.steps keyed by G, so
 * concurrent Gs never share it; the hook consumes it at the matching insn
 */
enum {
    STEP_INTO,  /* s: next line event, any frame (steps into calls) */
    STEP_OVER,  /* n: next line event at the same depth, or a return */
    STEP_FINISH /* finish: first line event after the frame returns */
};

/*
 * frame depth of cf: main is 0. The debug profile has no tail calls, so
 * frames are 1:1 with source calls and a depth identifies the frame chain
 */
static int dbg_frame_depth(CallFrame *cf)
{
    int depth = 0;
    for (CallFrame *f = cf->back; f; f = f->back) depth++;
    return depth;
}

/* the G's pending step request, NULL when none; called under dbg.lock */
static DbgStepReq *dbg_step_req(KoalaState *ks)
{
    DbgStepReq *reqs = VECTOR_ITEMS(&dbg.steps, DbgStepReq);
    int n = vector_size(&dbg.steps);
    for (int i = 0; i < n; i++) {
        if (reqs[i].ks == ks) return &reqs[i];
    }

    return NULL;
}

/* drop the G's step request (consumed at a stop, or the G was collected) */
static void dbg_step_drop(KoalaState *ks)
{
    DbgStepReq *reqs = VECTOR_ITEMS(&dbg.steps, DbgStepReq);
    int n = vector_size(&dbg.steps);
    for (int i = 0; i < n; i++) {
        if (reqs[i].ks == ks) {
            vector_remove(&dbg.steps, i, NULL);
            return;
        }
    }
}

/*
 * arm a step request at the current stop; only line events (insns with
 * lineinfo) can satisfy it
 */
static void dbg_step_begin(KoalaState *ks, CallFrame *cf, int mode)
{
    ModuleObject *m = (ModuleObject *)cf->module;
    LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);

    if (!dbg.steps_ready) {
        vector_init(&dbg.steps, sizeof(DbgStepReq));
        dbg.steps_ready = 1;
    }

    DbgStepReq *req = dbg_step_req(ks);
    if (!req) {
        DbgStepReq fresh = { .ks = ks };
        vector_push_back(&dbg.steps, &fresh);
        /* push_back may reallocate: look the entry up again */
        req = dbg_step_req(ks);
    }

    req->mode = mode;
    req->depth = dbg_frame_depth(cf);
    if (li) {
        req->line = li->lineno;
        req->file = li->filename;
    } else {
        req->line = 0;
        req->file = NULL;
    }
}

/*
 * whether this insn satisfies the G's pending step request. Pure C: no
 * allocation, no GC. Filenames are atoms, so pointer equality is exact.
 */
static int dbg_step_check(KoalaState *ks, CallFrame *cf)
{
    DbgStepReq *req = dbg_step_req(ks);
    if (!req) return 0;

    ModuleObject *m = (ModuleObject *)cf->module;
    LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);
    if (!li) return 0;

    int depth = dbg_frame_depth(cf);

    if (req->mode == STEP_FINISH) return depth < req->depth;

    int line_changed = li->lineno != req->line || li->filename != req->file;
    if (req->mode == STEP_INTO) {
        if (line_changed) return 1;
        return depth != req->depth;
    }

    /*
     * STEP_OVER: deeper frames are stepped over; the same depth means the
     * same frame (no tail calls in the debug profile), a shallower one is
     * the return of the stepped frame
     */
    if (depth < req->depth) return 1;
    if (depth == req->depth) return line_changed;
    return 0;
}

/*
 * the lineinfo of a frame's pc, NULL when the pc has none of its own:
 * a module-wide find_lineinfo would borrow the previous function's last
 * line for a prologue or a function whose body carries no lineinfo
 */
static LineInfo *dbg_frame_lineinfo(CallFrame *cf)
{
    ModuleObject *m = (ModuleObject *)cf->module;
    LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);
    if (li && (int)li->pc < cf->code->start_pc) return NULL;
    return li;
}

/*
 * print "> func() file:line" and the trimmed source line, Delve style:
 * the function name reads first and file:line matches the compiler's
 * diagnostic convention (clickable in terminals/editors)
 */
static void dbg_print_location(CallFrame *cf)
{
    CodeObject *co = cf->code;
    LineInfo *li = dbg_frame_lineinfo(cf);
    char namebuf[512];
    const char *name = dbg_func_display(co->name, namebuf, sizeof(namebuf));

    if (li) {
        printf("> %s() %s:%d\n", name, li->filename, li->lineno);
        print_source_line(li->filename, li->lineno);
    } else {
        printf("> %s()\n", name);
    }
}

/*
 * list [lineno-5, lineno+5] of filename with the -> marker at lineno, the
 * v1 'l' format. Shared by bare 'l' (the frame's line) and the 'l <n>' /
 * 'l <file>:<n>' variants (an explicit center line).
 */
static void dbg_list_source_at(const char *filename, int lineno)
{
    FILE *fp = fopen(filename, "r");
    if (!fp) {
        printf("cannot open source file '%s'\n", filename);
        return;
    }

    int lo = lineno - 5;
    if (lo < 1) lo = 1;
    int hi = lo + 10;

    char buf[512];
    int n = 1;
    while (fgets(buf, sizeof(buf), fp)) {
        if (n > hi) break;

        /*
         * A line longer than the buffer arrives in chunks: print the first
         * chunk only and drain the rest, so the following lines keep their
         * real line numbers (the -> marker must not drift).
         */
        size_t len = strlen(buf);
        if (len == sizeof(buf) - 1 && buf[len - 1] != '\n') {
            int c;
            while ((c = fgetc(fp)) != EOF && c != '\n') {
                /* discard the rest of the overlong line */
            }
        }

        if (n >= lo) {
            buf[strcspn(buf, "\r\n")] = '\0';
            const char *mark = "  ";
            if (n == lineno) mark = "->";
            printf("%4d %s %s\n", n, mark, buf);
        }
        n++;
    }

    fclose(fp);
}

/* 'l': list the source around the current line, 5 lines of context each side */
static void dbg_list_source(CallFrame *cf)
{
    ModuleObject *m = (ModuleObject *)cf->module;
    LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);
    if (!li) {
        printf("no line info\n");
        return;
    }

    dbg_list_source_at(li->filename, (int)li->lineno);
}

/*
 * 'bt': the koala call stack of the current G, frame #0 is the stopped one.
 * The debug profile has no inline/tail-call, frames are 1:1 with source calls.
 */
static void dbg_backtrace(CallFrame *top)
{
    int n = 0;
    for (CallFrame *cf = top; cf; cf = cf->back) {
        CodeObject *co = cf->code;
        LineInfo *li = dbg_frame_lineinfo(cf);
        char namebuf[512];
        const char *name = dbg_func_display(co->name, namebuf, sizeof(namebuf));

        if (li) {
            printf("  #%d %s() %s:%d\n", n, name, li->filename, li->lineno);
        } else {
            printf("  #%d %s()\n", n, name);
        }
        n++;
    }
}

/*
 * resolve a breakpoint argument in one module: 'name' is a function name
 * when line is 0 (break at its first statement), a file name otherwise.
 * Only the module's own functions are scanned: imported entries (index >=
 * num_funcs) carry pcs in their own code space.
 *
 * methods carry mangled names (Class$method): a dotted Class.method is
 * translated to the mangled form, and a bare method name matches the part
 * after the last '$'; exact function names always win over the suffix pass
 */
static int dbg_resolve_bp(ModuleObject *m, const char *name, uint32_t line, uint32_t *pc)
{
    if (line) {
        int found = dbg_find_line_pc(m, name, line);
        if (found < 0) return 0;

        *pc = (uint32_t)found;
        return 1;
    }

    /* dotted Class.method -> mangled Class$method */
    char mangled[256];
    const char *fn = name;
    if (strchr(name, '.')) {
        size_t len = strlen(name);
        if (len >= sizeof(mangled)) return 0;

        memcpy(mangled, name, len + 1);
        for (char *c = mangled; *c; c++) {
            if (*c == '.') *c = '$';
        }
        fn = mangled;
    }

    Object **funcs = VECTOR_ITEMS(&m->funcs, Object *);
    int n = m->num_funcs;
    for (int i = 0; i < n; i++) {
        if (!IS_CODE(funcs[i])) continue;

        CodeObject *co = (CodeObject *)funcs[i];
        if (!strcmp(co->name, fn)) {
            *pc = dbg_first_stmt_pc(m, co);
            return 1;
        }
    }

    /* bare method name: the suffix after the last '$' of a mangled name */
    if (!strchr(fn, '$')) {
        for (int i = 0; i < n; i++) {
            if (!IS_CODE(funcs[i])) continue;

            CodeObject *co = (CodeObject *)funcs[i];
            const char *dollar = strrchr(co->name, '$');
            if (dollar && !strcmp(dollar + 1, fn)) {
                *pc = dbg_first_stmt_pc(m, co);
                return 1;
            }
        }
    }

    return 0;
}

/*
 * cross-module fallback of 'b': the current module is searched first, then
 * the other loaded modules in registration order; the first match wins
 */
typedef struct _BpQuery {
    const char *name;
    uint32_t line;
    ModuleObject *skip; /* the current module, already searched */
    ModuleObject *hit;
    uint32_t pc;
} BpQuery;

static int dbg_bp_query_visit(Object *m, void *ud)
{
    BpQuery *q = ud;
    ModuleObject *mo = (ModuleObject *)m;
    if (mo == q->skip) return 0;

    if (!dbg_resolve_bp(mo, q->name, q->line, &q->pc)) return 0;

    q->hit = mo;
    return 1;
}

/*
 * module name of a qualified breakpoint ('b <module>:<func>' /
 * 'b <module>:<line>'): an exact path wins; otherwise a unique '/'-boundary
 * suffix (pkg_with -> test_pkg/pkg_with). An ambiguous suffix lists the
 * candidates and resolves to nothing
 */
typedef struct _ModQuery {
    const char *name;
    size_t len;
    ModuleObject *hit;
    int count;
    int print; /* second pass: list the ambiguous candidates */
} ModQuery;

static int dbg_mod_query_visit(Object *m, void *ud)
{
    ModQuery *q = ud;
    ModuleObject *mo = (ModuleObject *)m;
    const char *path = mo->path;
    size_t plen = strlen(path);

    if (!strcmp(path, q->name)) {
        q->hit = mo;
        q->count = 1;
        return 1;
    }

    if (plen > q->len && path[plen - q->len - 1] == '/' && !strcmp(path + plen - q->len, q->name)) {
        if (q->print) {
            printf("  %s\n", path);
            return 0;
        }

        q->hit = mo;
        q->count++;
    }

    return 0;
}

/* quiet: the caller prints its own not-found message (file:line fallback) */
static ModuleObject *dbg_find_module(const char *name, int quiet)
{
    ModQuery q = { .name = name, .len = strlen(name) };
    kl_foreach_module(dbg_mod_query_visit, &q);
    if (q.count == 1) return q.hit;

    if (q.count > 1) {
        printf("ambiguous module name: '%s', candidates:\n", name);
        q.print = 1;
        kl_foreach_module(dbg_mod_query_visit, &q);
        return NULL;
    }

    if (!quiet) printf("module not found: '%s'\n", name);
    return NULL;
}

/*
 * 'b': list breakpoints; 'b <line>': current file; 'b <file>:<line>' and
 * 'b <func>': the current module first, then the other loaded modules.
 * Qualified forms are precise (no fallback): 'b <module>:<func>' and
 * 'b <module>:<line>', the module given by path or a unique path suffix
 */
static void dbg_cmd_b(CallFrame *cf, const char *arg, int temporary)
{
    ModuleObject *m = (ModuleObject *)cf->module;

    if (!*arg) {
        if (!dbg.bps_ready || vector_empty(&dbg.bps)) {
            printf("no breakpoints\n");
            return;
        }

        Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
        int n = vector_size(&dbg.bps);
        for (int i = 0; i < n; i++) {
            char namebuf[512];
            printf("  %d  %s:%u in %s()", bps[i].num, bps[i].filename, bps[i].lineno,
                   dbg_func_display(bps[i].funcname, namebuf, sizeof(namebuf)));
            if (bps[i].hits > 0) printf("  (hit %d times)", bps[i].hits);
            printf("\n");
        }
        return;
    }

    /* all digits: a line in the current file */
    const char *p = arg;
    while (*p >= '0' && *p <= '9') p++;
    if (!*p) {
        LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);
        if (!li) {
            printf("no line info at the current pc\n");
            return;
        }

        uint32_t line = (uint32_t)strtoul(arg, NULL, 10);
        int pc = dbg_find_line_pc(m, li->filename, line);
        if (pc < 0) {
            printf("no line %u in '%s'\n", line, li->filename);
            return;
        }

        dbg_add_bp(m, (uint32_t)pc, temporary);
        return;
    }

    /* qualified: <file>:<line> / <module>:<line> / <module>:<func> */
    const char *colon = strchr(arg, ':');
    if (colon) {
        char lhs[256];
        size_t flen = (size_t)(colon - arg);
        if (flen == 0 || flen >= sizeof(lhs)) {
            printf("invalid breakpoint argument: '%s'\n", arg);
            return;
        }
        memcpy(lhs, arg, flen);
        lhs[flen] = '\0';

        const char *rhs = colon + 1;
        const char *q = rhs;
        while (*q >= '0' && *q <= '9') q++;

        if (*rhs && !*q) {
            /* <file>:<line> globally, then <module>:<line> */
            uint32_t line = (uint32_t)strtoul(rhs, NULL, 10);
            if (!line) {
                printf("no line 0 in '%s'\n", lhs);
                return;
            }

            uint32_t pc = 0;
            if (dbg_resolve_bp(m, lhs, line, &pc)) {
                dbg_add_bp(m, pc, temporary);
                return;
            }

            BpQuery bq = { .name = lhs, .line = line, .skip = m };
            kl_foreach_module(dbg_bp_query_visit, &bq);
            if (bq.hit) {
                dbg_add_bp(bq.hit, bq.pc, temporary);
                return;
            }

            ModuleObject *mo = dbg_find_module(lhs, 1);
            if (mo) {
                int found = dbg_find_line_pc(mo, NULL, line);
                if (found >= 0) {
                    dbg_add_bp(mo, (uint32_t)found, temporary);
                    return;
                }

                printf("no line %u in module '%s'\n", line, mo->path);
                return;
            }

            printf("no line %u in '%s'\n", line, lhs);
            return;
        }

        /* <module>:<func>: precise, no global fallback */
        if (!*rhs || strchr(rhs, ':')) {
            printf("invalid breakpoint argument: '%s'\n", arg);
            return;
        }

        ModuleObject *mo = dbg_find_module(lhs, 0);
        if (!mo) return;

        uint32_t pc = 0;
        if (!dbg_resolve_bp(mo, rhs, 0, &pc)) {
            printf("function not found: '%s' in module '%s'\n", rhs, mo->path);
            return;
        }

        dbg_add_bp(mo, pc, temporary);
        return;
    }

    /* function name: break at its first statement */
    ModuleObject *target = m;
    uint32_t pc = 0;
    if (!dbg_resolve_bp(m, arg, 0, &pc)) {
        BpQuery q = { .name = arg, .line = 0, .skip = m };
        kl_foreach_module(dbg_bp_query_visit, &q);
        if (!q.hit) {
            printf("function not found: '%s'\n", arg);
            return;
        }

        target = q.hit;
        pc = q.pc;
    }

    dbg_add_bp(target, pc, temporary);
}

/*
 * remove the record numbered num; 1 when removed, 0 when none. Silent: the
 * caller reports. Used by 'd' and by a tbreak firing once.
 */
static int dbg_remove_bp(int num)
{
    if (!dbg.bps_ready) return 0;

    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        if (bps[i].num == num) {
            vector_remove(&dbg.bps, i, NULL);
            return 1;
        }
    }

    return 0;
}

/* 'd <n>': delete breakpoint n */
static void dbg_cmd_d(const char *arg)
{
    const char *p = arg;
    while (*p >= '0' && *p <= '9') p++;
    if (!*arg || *p) {
        printf("usage: d <n>\n");
        return;
    }

    int num = atoi(arg);
    if (dbg_remove_bp(num)) {
        printf("deleted breakpoint %d\n", num);
        return;
    }

    printf("no breakpoint %d\n", num);
}

/* 'cl': delete all breakpoints */
static void dbg_cmd_cl(void)
{
    vector_clear(&dbg.bps);
    printf("deleted all breakpoints\n");
}

/*
 * 'enable [n]' / 'disable [n]': toggle one breakpoint, or all when bare.
 * Silent on success (gdb style); reports an unknown number. verb names the
 * command in the usage line.
 */
static void dbg_set_enabled(const char *arg, int enabled, const char *verb)
{
    if (!dbg.bps_ready || vector_empty(&dbg.bps)) {
        printf("no breakpoints\n");
        return;
    }

    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);

    if (!*arg) {
        for (int i = 0; i < n; i++) {
            bps[i].enabled = enabled;
        }
        return;
    }

    const char *p = arg;
    while (*p >= '0' && *p <= '9') p++;
    if (*p) {
        printf("usage: %s [n]\n", verb);
        return;
    }

    int num = atoi(arg);
    for (int i = 0; i < n; i++) {
        if (bps[i].num == num) {
            bps[i].enabled = enabled;
            return;
        }
    }

    printf("no breakpoint %d\n", num);
}

/* 'ignore <n> <count>': skip the next count hits of breakpoint n */
static void dbg_cmd_ignore(const char *arg)
{
    char *end = NULL;
    long num = strtol(arg, &end, 10);
    if (end == arg) {
        printf("usage: ignore <n> <count>\n");
        return;
    }

    while (*end == ' ' || *end == '\t') end++;
    char *end2 = NULL;
    long count = strtol(end, &end2, 10);
    if (end2 == end || count < 0) {
        printf("usage: ignore <n> <count>\n");
        return;
    }

    while (*end2 == ' ' || *end2 == '\t') end2++;
    if (*end2) {
        printf("usage: ignore <n> <count>\n");
        return;
    }

    if (!dbg.bps_ready) {
        printf("no breakpoint %ld\n", num);
        return;
    }

    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        if (bps[i].num == (int)num) {
            bps[i].ignore = (int)count;
            printf("will ignore next %ld hits of breakpoint %ld\n", count, num);
            return;
        }
    }

    printf("no breakpoint %ld\n", num);
}

/*
 * 'info break': the breakpoint table — the 'b' listing plus enabled state,
 * temporary disposition, remaining ignore count and hit count.
 */
static void dbg_cmd_info_break(void)
{
    if (!dbg.bps_ready || vector_empty(&dbg.bps)) {
        printf("no breakpoints\n");
        return;
    }

    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        char namebuf[512];
        printf("  %d  %s:%u in %s()", bps[i].num, bps[i].filename, bps[i].lineno,
               dbg_func_display(bps[i].funcname, namebuf, sizeof(namebuf)));
        if (bps[i].enabled) {
            printf("  enabled");
        } else {
            printf("  disabled");
        }
        if (bps[i].temporary) printf("  temporary");
        if (bps[i].ignore > 0) printf("  (ignore next %d hits)", bps[i].ignore);
        if (bps[i].hits > 0) printf("  (hit %d times)", bps[i].hits);
        printf("\n");
    }
}

/* non-empty and all decimal digits */
static int dbg_all_digits(const char *s)
{
    if (!*s) return 0;

    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
    }

    return 1;
}

/*
 * Print one value through its SLOT_FMT (the same Printable protocol as
 * print(x), so any printable object can be inspected). The call may run
 * koala code (a user fmt) and allocate, so:
 * - calibrate ks->stack_top to the stopped frame's register end: the GC
 *   scans [stack_base, stack_top + max_call_args) and the evaluation frame
 *   lands in the out-arg area above it;
 * - set the reentrancy guard so the dispatch hook ignores the evaluation.
 * The value itself stays rooted: it lives in cf->locals (below stack_top)
 * or in a module's values array (a permanent GC root). The formatter is
 * malloc'ed, not a GC object (kl_new_formatter), so it needs no root. No
 * koala allocation happens between kl_fmt_result and the printf, so the
 * result str needs no shadowstack root either.
 */
static void dbg_print_value(KoalaState *ks, CallFrame *cf, TValue *val)
{
    /* nil prints directly, no formatter needed (an unassigned local reads nil) */
    if (is_nil(val)) {
        printf("nil\n");
        return;
    }

    /* reserve the out-arg area too: a stop may hold staged call args (gh-141) */
    TValue *saved_top = ks->stack_top;
    ks->stack_top = cf->locals + cf->nlocals + cf->code->max_call_args;

    Formatter *fmt = kl_new_formatter(64);
    TValue args[] = { *val, obj_value(fmt) };

    /*
     * save/restore, not clear: under kldb v2 this runs nested inside the
     * Koala callback, which already holds the guard; clearing it here would
     * let the hook re-enter and self-deadlock on dbg.lock (gh-141).
     */
    int saved_in_eval = dbg.in_eval;
    dbg.eval_tid = pthread_self();
    dbg.eval_ks = ks;
    dbg.in_eval = 1;
    TValue ret = kl_call_slot(args, 2, SLOT_FMT);
    dbg.in_eval = saved_in_eval;

    ks->stack_top = saved_top;

    if (is_error(&ret)) {
        /*
         * the evaluation raised: report and clear, the program must be able
         * to continue as if nothing happened
         */
        Object *exc = pop_exc();
        char *msg = kl_exc_get_msg(exc);
        if (msg) {
            printf("error: %s\n", msg);
        } else {
            printf("error: evaluation failed\n");
        }
        kl_free_exc(exc);
        kl_free_formatter(fmt);
        return;
    }

    Object *so = kl_fmt_result(fmt);
    printf("%.*s\n", (int)STR_LEN(so), STR_BUF(so));
    kl_free_formatter(fmt);
}

/*
 * Resolve a base name to its value slot in the selected frame: a raw register
 * r<i>, a named local (debug name table), or a global visible in the frame's
 * module (own or imported). Returns NULL when the name is in neither table
 * (eliminated by opt, or never existed).
 */
static TValue *dbg_find_name(CallFrame *cf, const char *name)
{
    /* raw slot: r<i> */
    if (name[0] == 'r' && dbg_all_digits(name + 1)) {
        int slot = atoi(name + 1);
        if (slot < cf->nlocals) return &cf->locals[slot];
        return NULL;
    }

    /* named local: simple RA keeps the slot stable for the whole function */
    CodeObject *co = cf->code;
    LocalName *lns = VECTOR_ITEMS(&co->local_names, LocalName);
    int n = vector_size(&co->local_names);
    for (int i = 0; i < n; i++) {
        if (strcmp(lns[i].name, name)) continue;

        if (lns[i].slot < (uint32_t)cf->nlocals) return &cf->locals[lns[i].slot];
        break;
    }

    /*
     * global: own globals and imported ones share the vector; a GlobalObject
     * names its value's real owner module and index
     */
    ModuleObject *m = (ModuleObject *)cf->module;
    Object **gs = VECTOR_ITEMS(&m->globals, Object *);
    int ng = vector_size(&m->globals);
    for (int i = 0; i < ng; i++) {
        GlobalObject *g = (GlobalObject *)gs[i];
        if (strcmp(g->name, name)) continue;

        ModuleObject *gm = (ModuleObject *)g->module;
        return &gm->values[g->index];
    }

    return NULL;
}

/*
 * Read one named field of an object value through its type's member table:
 * TypeObject.members (name -> FieldObject) gives the index into the instance's
 * fields[]. Quiet: returns NULL when the value is not a class instance or has
 * no such field, the caller reports. Uses runtime metadata, not debug info,
 * so it keeps working after opt (issue-gh-138).
 */
static TValue *dbg_field_value(TValue *val, const char *name)
{
    if (!is_ref(val) && !is_intf(val)) return NULL;

    Object *obj = to_obj(val);
    TypeObject *tp = OB_TYPE(obj);
    if (!(tp->flags & TP_FLAGS_CLASS)) return NULL;

    Object *member = stbl_find_obj(&tp->members, (char *)name);
    if (!member || !IS_TYPE(member, &field_type)) return NULL;

    FieldObject *field = (FieldObject *)member;
    InstObject *inst = (InstObject *)obj;
    if (field->index < 0 || (size_t)field->index >= inst->_nfields) return NULL;

    return &inst->fields[field->index];
}

/*
 * Walk the '.f1.f2...' chain of 'p base.f1.f2' (issue-gh-138 A). Each step
 * reads a field of the current object; the first failing step is reported
 * (not an object / no such field, issue-gh-138 C) and NULL returned. On
 * success returns the final field's value slot. `path` tracks the dotted
 * prefix of the current value for the not-an-object diagnostic.
 */
static TValue *dbg_walk_fields(TValue *val, const char *base, const char *chain)
{
    char path[512];
    int plen = snprintf(path, sizeof(path), "%s", base);

    const char *p = chain;
    while (*p) {
        const char *end = strchr(p, '.');
        size_t len;
        if (end) {
            len = (size_t)(end - p);
        } else {
            len = strlen(p);
        }

        if (len == 0 || len >= 256) {
            printf("invalid field expression '%s'\n", chain);
            return NULL;
        }

        char name[256];
        memcpy(name, p, len);
        name[len] = '\0';

        TValue *fv = dbg_field_value(val, name);
        if (!fv) {
            if (is_ref(val) || is_intf(val)) {
                TypeObject *tp = OB_TYPE(to_obj(val));
                printf("no field '%s' on %s\n", name, tp->name);
            } else {
                printf("'%s' is not an object\n", path);
            }
            return NULL;
        }

        /* extend the displayed path with the field just read */
        if (plen + 1 + (int)len < (int)sizeof(path)) {
            path[plen] = '.';
            memcpy(path + plen + 1, name, len + 1);
            plen += 1 + (int)len;
        }

        val = fv;
        if (!end) break;
        p = end + 1;
    }

    return val;
}

/*
 * 'p <name>': a named local of the selected frame (debug name table), else a
 * global visible in its module (own or imported); 'p r<i>': a raw register
 * slot. A name in neither table was eliminated by opt (or never existed):
 * report it, never show a wrong value (docs/koala_debug.md §5).
 *
 * 'p obj.field[.field...]' reads fields through the runtime type member table
 * (issue-gh-138 A); a bare name that is not a local/global falls back to
 * self.<name> inside a method, matching Koala's implicit self access
 * (issue-gh-138 B).
 */
static void dbg_cmd_p(KoalaState *ks, CallFrame *cf, const char *arg)
{
    if (!*arg) {
        printf("usage: p <name> | p r<i> | p <obj>.<field>\n");
        return;
    }

    /* split the base name from the optional '.field' chain */
    const char *dot = strchr(arg, '.');
    char base[256];
    if (dot) {
        size_t blen = (size_t)(dot - arg);
        if (blen == 0 || blen >= sizeof(base)) {
            printf("invalid expression '%s'\n", arg);
            return;
        }
        memcpy(base, arg, blen);
        base[blen] = '\0';
    } else {
        snprintf(base, sizeof(base), "%s", arg);
    }

    TValue *val = dbg_find_name(cf, base);

    /* explicit field chain: base must resolve, then walk the fields */
    if (dot) {
        if (!val) {
            printf("no local or global named '%s' (optimized away?)\n", base);
            return;
        }

        val = dbg_walk_fields(val, base, dot + 1);
        if (val) dbg_print_value(ks, cf, val);
        return;
    }

    if (val) {
        dbg_print_value(ks, cf, val);
        return;
    }

    /*
     * bare name missed: inside a method a bare field name means self.<name>
     * (implicit self access). Fall back to self's field, labelled so it is
     * not mistaken for a local (issue-gh-138 B).
     */
    TValue *self = dbg_find_name(cf, "self");
    if (self) {
        TValue *fv = dbg_field_value(self, base);
        if (fv) {
            printf("self.%s = ", base);
            dbg_print_value(ks, cf, fv);
            return;
        }
    }

    /* a raw register out of range keeps its specific diagnostic */
    if (base[0] == 'r' && dbg_all_digits(base + 1)) {
        char namebuf[512];
        printf("no register r%d in %s() (%d slots)\n", atoi(base + 1),
               dbg_func_display(cf->code->name, namebuf, sizeof(namebuf)), cf->nlocals);
        return;
    }

    printf("no local or global named '%s' (optimized away?)\n", base);
}

/*
 * 'l [spec]': bare lists around the selected frame's line; '<n>' centers
 * line n of that frame's file; '<file>:<n>' centers line n of the given
 * file, resolved against the selected frame's module like 'b' (full path
 * or '/'-suffix match), falling back to the literal name when unknown.
 */
static void dbg_cmd_l(CallFrame *sel, const char *arg)
{
    if (!arg[0]) {
        dbg_list_source(sel);
        return;
    }

    ModuleObject *m = (ModuleObject *)sel->module;

    /* '<file>:<n>' */
    const char *colon = strchr(arg, ':');
    if (colon) {
        char file[256];
        size_t flen = (size_t)(colon - arg);
        if (flen == 0 || flen >= sizeof(file)) {
            printf("usage: l [<n> | <file>:<n>]\n");
            return;
        }
        memcpy(file, arg, flen);
        file[flen] = '\0';

        if (!dbg_all_digits(colon + 1)) {
            printf("usage: l [<n> | <file>:<n>]\n");
            return;
        }

        /* resolve to a known source path (suffix match), else use it literally */
        const char *path = file;
        LineInfo *items = VECTOR_ITEMS(&m->lineinfos, LineInfo);
        int n = vector_size(&m->lineinfos);
        for (int i = 0; i < n; i++) {
            if (dbg_file_match(items[i].filename, file)) {
                path = items[i].filename;
                break;
            }
        }

        dbg_list_source_at(path, atoi(colon + 1));
        return;
    }

    /* '<n>': center line n of the selected frame's file */
    if (!dbg_all_digits(arg)) {
        printf("usage: l [<n> | <file>:<n>]\n");
        return;
    }

    LineInfo *li = dbg_frame_lineinfo(sel);
    if (!li) {
        printf("no line info\n");
        return;
    }

    dbg_list_source_at(li->filename, atoi(arg));
}

/*
 * number of parameter slots: the declared args plus a method's implicit
 * self (slot 0). Slots [0, nparams) are parameters, the rest are locals;
 * simple RA keeps a named local's slot stable for the whole function.
 */
static int dbg_param_slots(CodeObject *co)
{
    int n = co->nargs;
    if (co->flags & CODE_FLAG_METH) n++;
    return n;
}

/*
 * 'info locals' / 'info args': print "  name = value" for each named local
 * of the frame. want_args selects parameters (slot < nparams) vs the other
 * locals; a name whose slot is out of the frame's range (optimized away) is
 * skipped. Values print through dbg_print_value (the 'p' protocol).
 */
static void dbg_info_names(KoalaState *ks, CallFrame *cf, int want_args)
{
    CodeObject *co = cf->code;
    int nparams = dbg_param_slots(co);
    LocalName *lns = VECTOR_ITEMS(&co->local_names, LocalName);
    int n = vector_size(&co->local_names);
    int shown = 0;

    for (int i = 0; i < n; i++) {
        int is_arg = lns[i].slot < (uint32_t)nparams;
        if (is_arg != want_args) continue;
        if (lns[i].slot >= (uint32_t)cf->nlocals) continue;

        printf("  %s = ", lns[i].name);
        dbg_print_value(ks, cf, &cf->locals[lns[i].slot]);
        shown++;
    }

    if (!shown) {
        if (want_args) {
            printf("no args\n");
        } else {
            printf("no locals\n");
        }
    }
}

/* 'info frame': describe the selected frame (number, function, location) */
static void dbg_cmd_info_frame(int fi, CallFrame *cf)
{
    CodeObject *co = cf->code;
    LineInfo *li = dbg_frame_lineinfo(cf);
    char namebuf[512];
    const char *name = dbg_func_display(co->name, namebuf, sizeof(namebuf));

    if (li) {
        printf("frame #%d: %s() %s:%d\n", fi, name, li->filename, li->lineno);
    } else {
        printf("frame #%d: %s()\n", fi, name);
    }
}

/*
 * the (kldb) command loop; returns on 'c' (continue) or a step command
 * (s/n/finish, arming a per-G request), exits the process on 'q'.
 * Most commands are pure C; 'p' evaluates koala code (fmt) under the
 * reentrancy guard with a calibrated stack_top (see dbg_print_value).
 */
static void dbg_cmd_loop(KoalaState *ks, CallFrame *cf)
{
    char line[256];

    /*
     * selected frame for l/p/b: starts at the stopped frame, moved by
     * frame/up/down, reset at every stop. s/n/finish always act on the
     * stopped frame itself, never on the selection.
     */
    CallFrame *sel = cf;

    for (;;) {
        printf("(kldb) ");
        fflush(stdout);

        /* EOF on stdin: continue, so a piped command script ends cleanly */
        if (!fgets(line, sizeof(line), stdin)) return;

        /*
         * An overlong line: drop its remainder so the tail is not parsed as
         * more commands, and ignore the truncated command itself. A line of
         * exactly the buffer size ending at EOF is a complete command.
         */
        if (!strchr(line, '\n') && !feof(stdin)) {
            int c;
            int dropped = 0;
            while ((c = fgetc(stdin)) != EOF && c != '\n') {
                dropped = 1;
            }
            if (dropped) {
                printf("command too long (max %d chars), ignored\n", (int)sizeof(line) - 1);
                continue;
            }
        }

        line[strcspn(line, "\r\n")] = '\0';
        char *cmd = line;
        while (*cmd == ' ' || *cmd == '\t') cmd++;

        /* an empty line repeats the last step command, pdb style */
        if (!*cmd) {
            if (!dbg.last_cmd[0]) continue;
            strcpy(line, dbg.last_cmd);
            cmd = line;
        }

        /*
         * split the first word (command) from the rest (argument). Only
         * s/n/finish are remembered for empty-line repeat (pdb only repeats
         * stepping commands); any other command clears the memory so a blank
         * line after it is a no-op, not a surprising re-run of p/b/etc.
         */
        char *arg = strchr(cmd, ' ');
        if (arg) {
            *arg++ = '\0';
            while (*arg == ' ' || *arg == '\t') arg++;
        } else {
            arg = cmd + strlen(cmd);
        }

        if (!strcmp(cmd, "c") || !strcmp(cmd, "continue")) return;

        if (!strcmp(cmd, "q") || !strcmp(cmd, "quit")) exit(0);

        if (!strcmp(cmd, "s") || !strcmp(cmd, "step")) {
            strcpy(dbg.last_cmd, "s");
            dbg_step_begin(ks, cf, STEP_INTO);
            return;
        }

        if (!strcmp(cmd, "n") || !strcmp(cmd, "next")) {
            strcpy(dbg.last_cmd, "n");
            dbg_step_begin(ks, cf, STEP_OVER);
            return;
        }

        if (!strcmp(cmd, "finish")) {
            if (!cf->back) {
                printf("cannot finish: bottom frame\n");
                continue;
            }
            strcpy(dbg.last_cmd, "finish");
            dbg_step_begin(ks, cf, STEP_FINISH);
            return;
        }

        /* non-step commands are not repeatable */
        dbg.last_cmd[0] = '\0';

        if (!strcmp(cmd, "l") || !strcmp(cmd, "list")) {
            dbg_cmd_l(sel, arg);
            continue;
        }

        if (!strcmp(cmd, "bt") || !strcmp(cmd, "where")) {
            dbg_backtrace(ks->cf);
            continue;
        }

        if (!strcmp(cmd, "b") || !strcmp(cmd, "break")) {
            dbg_cmd_b(sel, arg, 0);
            continue;
        }

        if (!strcmp(cmd, "d") || !strcmp(cmd, "delete")) {
            dbg_cmd_d(arg);
            continue;
        }

        if (!strcmp(cmd, "cl") || !strcmp(cmd, "clear")) {
            dbg_cmd_cl();
            continue;
        }

        if (!strcmp(cmd, "tbreak")) {
            dbg_cmd_b(sel, arg, 1);
            continue;
        }

        if (!strcmp(cmd, "enable")) {
            dbg_set_enabled(arg, 1, "enable");
            continue;
        }

        if (!strcmp(cmd, "disable")) {
            dbg_set_enabled(arg, 0, "disable");
            continue;
        }

        if (!strcmp(cmd, "ignore")) {
            dbg_cmd_ignore(arg);
            continue;
        }

        if (!strcmp(cmd, "info")) {
            if (!strcmp(arg, "break") || !strcmp(arg, "breakpoints")) {
                dbg_cmd_info_break();
            } else if (!strcmp(arg, "locals")) {
                dbg_info_names(ks, sel, 0);
            } else if (!strcmp(arg, "args")) {
                dbg_info_names(ks, sel, 1);
            } else if (!strcmp(arg, "frame")) {
                int fi = 0;
                for (CallFrame *f = cf; f && f != sel; f = f->back) fi++;
                dbg_cmd_info_frame(fi, sel);
            } else {
                printf("unknown info subcommand: '%s'\n", arg);
            }
            continue;
        }

        if (!strcmp(cmd, "p")) {
            dbg_cmd_p(ks, sel, arg);
            continue;
        }

        /* frame selection, numbered like bt: #0 is the stopped frame */
        if (!strcmp(cmd, "frame")) {
            if (!dbg_all_digits(arg)) {
                printf("usage: frame <n>\n");
                continue;
            }

            int num = atoi(arg);
            CallFrame *f = cf;
            for (int i = 0; i < num && f; i++) f = f->back;
            if (!f) {
                printf("no frame %d\n", num);
                continue;
            }

            sel = f;
            dbg_print_location(sel);
            continue;
        }

        if (!strcmp(cmd, "up")) {
            if (!sel->back) {
                printf("already at the outermost frame\n");
                continue;
            }

            sel = sel->back;
            dbg_print_location(sel);
            continue;
        }

        if (!strcmp(cmd, "down")) {
            if (sel == cf) {
                printf("already at the innermost frame\n");
                continue;
            }

            CallFrame *f = cf;
            while (f->back != sel) f = f->back;
            sel = f;
            dbg_print_location(sel);
            continue;
        }

        printf("unknown command: '%s'\n", cmd);
    }
}

void kl_debug_g_free(KoalaState *ks)
{
    if (!kl_debug_on) return;

    pthread_mutex_lock(&dbg.dead_lock);

    if (!dbg.dead_ready) {
        vector_init(&dbg.dead_gs, sizeof(KoalaState *));
        dbg.dead_ready = 1;
    }
    vector_push_back(&dbg.dead_gs, &ks);

    pthread_mutex_unlock(&dbg.dead_lock);
}

/*
 * drop step requests of collected Gs; called under dbg.lock. Pruning here
 * (before any detection) also makes address reuse safe: a new G allocated at
 * a dead G's address can only arm a step after passing this point.
 */
static void dbg_prune_dead_gs(void)
{
    pthread_mutex_lock(&dbg.dead_lock);

    KoalaState **dead = VECTOR_ITEMS(&dbg.dead_gs, KoalaState *);
    int n = vector_size(&dbg.dead_gs);
    for (int i = 0; i < n; i++) {
        dbg_step_drop(dead[i]);
    }
    vector_clear(&dbg.dead_gs);

    pthread_mutex_unlock(&dbg.dead_lock);
}

/*---------------------------------------------------------------------------+
 |   kldb v2: the Koala command loop (docs/koala_debug.md §10, gh-141)        |
 |                                                                           |
 |   Additions only: the v1 C loop above stays as the fallback. At a stop    |
 |   dbg_prompt hands control to the registered Koala callback, which drives |
 |   the prompt through the kl_dbg_* primitives and returns an action code.  |
 +---------------------------------------------------------------------------*/

/*
 * perm GC root holding the callback value: its _mark traces the function on
 * every collection, so the registration survives any number of GCs without
 * touching the VM structs.
 */
typedef struct _DbgCbRoot {
    OBJECT_HEAD
    TValue fn;
} DbgCbRoot;

static void dbg_cb_root_mark(Object *self)
{
    DbgCbRoot *root = (DbgCbRoot *)self;
    gc_mark_value(&root->fn);
}

static TypeObject dbg_cb_root_type = {
    ._type = &type_type,
    .name = "kldb_cb_root",
    ._mark = dbg_cb_root_mark,
};

void kl_dbg_register(TValue *fn)
{
    if (!is_ref(fn)) {
        printf("kldb: on_stop must be a function\n");
        return;
    }

    Object *ob = to_obj(fn);
    if (!IS_CODE(ob) && !IS_CFUNC(ob)) {
        printf("kldb: on_stop must be a function\n");
        return;
    }

    if (!dbg.cb_root) {
        DbgCbRoot *root = gc_alloc_perm_obj(root, 1);
        INIT_OBJECT_HEAD(root, &dbg_cb_root_type, 0);
        root->fn = nil_value;
        dbg.cb_root = root;
    }

    dbg.cb_root->fn = *fn;
}

/* frame fi of the stopped G (0 is the stopped frame); NULL when invalid */
static CallFrame *dbg_frame_at(int fi)
{
    if (!dbg.in_prompt || fi < 0) return NULL;

    CallFrame *f = dbg.stop_cf;
    for (int i = 0; i < fi && f; i++) f = f->back;
    return f;
}

/*
 * the named locals (params + locals) of frame fi as a list[str], for Tab
 * completion (step 5e) and 'info frame'. Names whose slot is out of the
 * frame's range (optimized away) are skipped; an invalid fi gives an empty
 * list. The list and each new string are shadowstack-rooted across the
 * allocations (kl_list_append may grow the backing array).
 */
static Object *dbg_local_names(int fi)
{
    Object *list = kl_new_list();
    Object *sobj = NULL;
    kl_gc_protect(&list, &sobj);

    CallFrame *cf = dbg_frame_at(fi);
    if (!cf) return list;

    CodeObject *co = cf->code;
    LocalName *lns = VECTOR_ITEMS(&co->local_names, LocalName);
    int n = vector_size(&co->local_names);
    for (int i = 0; i < n; i++) {
        if (lns[i].slot >= (uint32_t)cf->nlocals) continue;

        TValue s = kl_val_str(lns[i].name);
        sobj = to_obj(&s);
        kl_list_append(list, s);
        sobj = NULL;
    }

    return list;
}

int kl_dbg_frame_count(void)
{
    if (!dbg.in_prompt) return 0;

    int n = 0;
    for (CallFrame *f = dbg.stop_cf; f; f = f->back) n++;
    return n;
}

void kl_dbg_location(int fi)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_print_location(f);
}

void kl_dbg_backtrace(void)
{
    if (!dbg.in_prompt) return;

    /* start below the callback's own frames: bt shows the program, not kldb */
    dbg_backtrace(dbg.stop_cf);
}

void kl_dbg_list(int fi)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_list_source(f);
}

void kl_dbg_print(int fi, const char *expr)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_cmd_p(dbg.stop_ks, f, expr);
}

void kl_dbg_break(int fi, const char *arg)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_cmd_b(f, arg, 0);
}

void kl_dbg_delete(const char *arg)
{
    if (!dbg.in_prompt) return;
    dbg_cmd_d(arg);
}

void kl_dbg_clear(void)
{
    if (!dbg.in_prompt) return;
    dbg_cmd_cl();
}

void kl_dbg_tbreak(int fi, const char *arg)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_cmd_b(f, arg, 1);
}

void kl_dbg_enable(const char *arg)
{
    if (!dbg.in_prompt) return;
    dbg_set_enabled(arg, 1, "enable");
}

void kl_dbg_disable(const char *arg)
{
    if (!dbg.in_prompt) return;
    dbg_set_enabled(arg, 0, "disable");
}

void kl_dbg_ignore(const char *arg)
{
    if (!dbg.in_prompt) return;
    dbg_cmd_ignore(arg);
}

void kl_dbg_info_break(void)
{
    if (!dbg.in_prompt) return;
    dbg_cmd_info_break();
}

void kl_dbg_info_locals(int fi)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_info_names(dbg.stop_ks, f, 0);
}

void kl_dbg_info_args(int fi)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_info_names(dbg.stop_ks, f, 1);
}

void kl_dbg_info_frame(int fi)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_cmd_info_frame(fi, f);
}

void kl_dbg_list_arg(int fi, const char *arg)
{
    CallFrame *f = dbg_frame_at(fi);
    if (!f) {
        printf("no frame %d\n", fi);
        return;
    }

    dbg_cmd_l(f, arg);
}

Object *kl_dbg_locals(int fi)
{
    return dbg_local_names(fi);
}

/*
 * run the Koala callback once at a stop; returns its action code, or -1 on
 * error / yield violation (the caller falls back to the v1 C loop). The
 * whole callback runs under the reentrancy guard with a calibrated
 * stack_top, exactly like a 'p' evaluation (dbg_print_value).
 */
static int dbg_run_callback(KoalaState *ks, CallFrame *cf)
{
    /* the C location report must reach the pipe before the Koala prompt */
    fflush(stdout);

    dbg.stop_ks = ks;
    dbg.stop_cf = cf;
    dbg.in_prompt = 1;

    /*
     * Place the callback frame above the stopped frame's FULL register file,
     * including its out-arg area (max_call_args). A stop can land on a call
     * instruction whose arguments are already staged in those slots; placing
     * the callback at locals + nlocals would clobber them and the resumed
     * call would read garbage (gh-141). The GC scan bound uses the same area.
     */
    TValue *saved_top = ks->stack_top;
    ks->stack_top = cf->locals + cf->nlocals + cf->code->max_call_args;

    dbg.eval_tid = pthread_self();
    dbg.eval_ks = ks;
    dbg.in_eval = 1;

    Object *fn = to_obj(&dbg.cb_root->fn);
    TValue ret;
    if (IS_CFUNC(fn)) {
        ret = kl_call_cfunc(fn, NULL, 0);
    } else {
        ret = kl_call_code(fn, NULL, 0);
    }

    dbg.in_eval = 0;
    dbg.in_prompt = 0;
    ks->stack_top = saved_top;

    if (dbg.yield_bad) {
        dbg.yield_bad = 0;
        printf("kldb: the command loop yielded; falling back to the built-in loop\n");
        return -1;
    }

    if (is_error(&ret)) {
        Object *exc = pop_exc();
        char *msg = kl_exc_get_msg(exc);
        if (msg) {
            printf("kldb: %s\n", msg);
        } else {
            printf("kldb: the command loop failed\n");
        }
        kl_free_exc(exc);
        return -1;
    }

    if (!is_int(&ret)) {
        printf("kldb: on_stop must return an action code (int)\n");
        return -1;
    }

    return (int)ret.ival;
}

/*
 * Native bindings of the koala/kldb package: 'link "koala"' resolves
 * kldb_native_lib_init in this executable, so the primitives need no shim
 * library. Each binding is a thin forwarder to the mechanism above.
 */

static TValue kldb_register(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_register(&args[0]);
    return nil_value;
}

static TValue kldb_frame_count(TValue *self, TValue *args, int nargs)
{
    (void)self;
    (void)args;
    ASSERT(nargs == 0);
    return int64_value(kl_dbg_frame_count());
}

static TValue kldb_location(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_location(kl_arg_int(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_backtrace(TValue *self, TValue *args, int nargs)
{
    (void)self;
    (void)args;
    ASSERT(nargs == 0);
    kl_dbg_backtrace();
    fflush(stdout);
    return nil_value;
}

static TValue kldb_list_source(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_list(kl_arg_int(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_print_value(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 2);
    kl_dbg_print(kl_arg_int(0), kl_arg_str(1));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_set(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 2);
    kl_dbg_break(kl_arg_int(0), kl_arg_str(1));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_del(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_delete(kl_arg_str(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_clear(TValue *self, TValue *args, int nargs)
{
    (void)self;
    (void)args;
    ASSERT(nargs == 0);
    kl_dbg_clear();
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_tbreak(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 2);
    kl_dbg_tbreak(kl_arg_int(0), kl_arg_str(1));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_enable(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_enable(kl_arg_str(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_disable(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_disable(kl_arg_str(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_ignore(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_ignore(kl_arg_str(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_break_info(TValue *self, TValue *args, int nargs)
{
    (void)self;
    (void)args;
    ASSERT(nargs == 0);
    kl_dbg_info_break();
    fflush(stdout);
    return nil_value;
}

static TValue kldb_info_locals(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_info_locals(kl_arg_int(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_info_args(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_info_args(kl_arg_int(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_info_frame(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    kl_dbg_info_frame(kl_arg_int(0));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_list_arg(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 2);
    kl_dbg_list_arg(kl_arg_int(0), kl_arg_str(1));
    fflush(stdout);
    return nil_value;
}

static TValue kldb_locals(TValue *self, TValue *args, int nargs)
{
    (void)self;
    ASSERT(nargs == 1);
    Object *list = kl_dbg_locals(kl_arg_int(0));
    return obj_value(list);
}

void kldb_native_lib_init(NativeLib *lib)
{
    kl_reg_func(lib, "register", kldb_register);
    kl_reg_func(lib, "frame_count", kldb_frame_count);
    kl_reg_func(lib, "location", kldb_location);
    kl_reg_func(lib, "backtrace", kldb_backtrace);
    kl_reg_func(lib, "list_source", kldb_list_source);
    kl_reg_func(lib, "print_value", kldb_print_value);
    kl_reg_func(lib, "break_set", kldb_break_set);
    kl_reg_func(lib, "break_del", kldb_break_del);
    kl_reg_func(lib, "break_clear", kldb_break_clear);
    kl_reg_func(lib, "break_tbreak", kldb_break_tbreak);
    kl_reg_func(lib, "break_enable", kldb_break_enable);
    kl_reg_func(lib, "break_disable", kldb_break_disable);
    kl_reg_func(lib, "break_ignore", kldb_break_ignore);
    kl_reg_func(lib, "break_info", kldb_break_info);
    kl_reg_func(lib, "info_locals", kldb_info_locals);
    kl_reg_func(lib, "info_args", kldb_info_args);
    kl_reg_func(lib, "info_frame", kldb_info_frame);
    kl_reg_func(lib, "list_arg", kldb_list_arg);
    kl_reg_func(lib, "locals", kldb_locals);
}

/*
 * the prompt at a stop: the Koala callback when registered, else the v1 C
 * loop. Step actions arm the same per-G requests as v1; 'finish' at the
 * bottom frame reports and re-enters the callback, like the C loop does.
 */
static void dbg_prompt(KoalaState *ks, CallFrame *cf)
{
    if (!dbg.cb_root) {
        dbg_cmd_loop(ks, cf);
        return;
    }

    for (;;) {
        int action = dbg_run_callback(ks, cf);
        if (action < 0) {
            dbg_cmd_loop(ks, cf);
            return;
        }

        if (action == KL_DBG_CONTINUE) return;

        if (action == KL_DBG_QUIT) exit(0);

        if (action == KL_DBG_STEP) {
            strcpy(dbg.last_cmd, "s");
            dbg_step_begin(ks, cf, STEP_INTO);
            return;
        }

        if (action == KL_DBG_NEXT) {
            strcpy(dbg.last_cmd, "n");
            dbg_step_begin(ks, cf, STEP_OVER);
            return;
        }

        if (action == KL_DBG_FINISH) {
            if (!cf->back) {
                printf("cannot finish: bottom frame\n");
                continue;
            }
            strcpy(dbg.last_cmd, "finish");
            dbg_step_begin(ks, cf, STEP_FINISH);
            return;
        }

        printf("kldb: invalid action code %d\n", action);
    }
}

/* a brief spin hint while waiting for dbg.lock (no-op on other archs) */
static inline void dbg_spin_hint(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

/*
 * Acquire dbg.lock, counting this thread as stopped at a GC safepoint while
 * it blocks (gh-143). A bare blocking lock here deadlocks the GC: the prompt
 * owner holds dbg.lock across the whole prompt and may allocate (the Koala
 * loop parses every line, 'p' evaluates), triggering a collection whose
 * stop-the-world waits for every mutator to reach a safepoint. A G blocked on
 * dbg.lock never polls, so gc_wait_stopped never completes: the prompt waits
 * for the GC, the GC waits for this G, this G waits for the prompt's lock.
 *
 * Spin briefly on trylock first: the lock is taken at every instruction in
 * the debug profile, so short contention is common and must not pay a futex
 * syscall per instruction. Only a genuinely long wait (the prompt blocked on
 * input) falls through to the safepoint-counted blocking lock, the same
 * enter/leave convention the blocking syscalls use (fs read, waitpid, ...).
 */
static void dbg_lock_acquire(void)
{
    for (int i = 0; i < 100; i++) {
        if (pthread_mutex_trylock(&dbg.lock) == 0) return;
        dbg_spin_hint();
    }

    /* long wait: off the heap while blocked, the GC does not wait for us */
    kl_enter_safepoint();
    pthread_mutex_lock(&dbg.lock);
    kl_leave_safepoint();
}

void kl_debug_at_insn(KoalaState *ks, CallFrame *cf)
{
    /*
     * 'p' evaluation re-enters the interpreter: never debug the debugger.
     * Only the evaluating thread fast-returns (it holds lock; a yield inside
     * the evaluated code may schedule another G on the same thread, which
     * must not self-deadlock either). Gs on other threads fall through and
     * block on lock below, keeping the program frozen during evaluation.
     */
    if (dbg.in_eval && pthread_equal(pthread_self(), dbg.eval_tid)) {
        /*
         * yield guard (§10.4): during the Koala prompt only the stopped G
         * may run on this thread; any other G here means the prompt yielded
         * and stop-the-world is broken. Flag it: dbg_run_callback falls back
         * to the C loop. The G is still let through (blocking would deadlock
         * on the lock its own thread holds).
         */
        if (dbg.in_prompt && ks != dbg.eval_ks) dbg.yield_bad = 1;
        return;
    }

    /*
     * debug profile only: taking the lock at every insn keeps all debugger
     * state inside the context (the VM structs carry none) and serializes
     * the prompt owner against the other Gs
     */
    dbg_lock_acquire();

    dbg_prune_dead_gs();

    if (dbg.state == DBG_INIT) {
        ModuleObject *m = (ModuleObject *)cf->module;
        CodeObject *co = cf->code;

        /* stop at the first statement of the module's main function */
        if (m->main && IS_CODE(m->main) && (Object *)co == m->main) {
            static uint32_t main_pc;
            static int main_pc_set;
            if (!main_pc_set) {
                main_pc = dbg_first_stmt_pc(m, co);
                main_pc_set = 1;
            }

            if (cf->pc == main_pc) {
                dbg.state = DBG_STOPPED;
                dbg_print_location(cf);
                dbg_prompt(ks, cf);
                dbg.state = DBG_RUNNING;
            }
        }
    } else if (dbg.state == DBG_RUNNING) {
        ModuleObject *m = (ModuleObject *)cf->module;
        Breakpoint *bp = dbg_bp_at(m, cf->pc);
        int step_hit = dbg_step_check(ks, cf);

        /*
         * a disabled breakpoint is invisible; an ignored one counts the hit
         * and decrements its ignore count without stopping; a temporary one
         * (tbreak) stops once and is removed.
         */
        int bp_stop = 0;
        int temp_num = -1;
        if (bp && bp->enabled) {
            bp->hits++;
            if (bp->ignore > 0) {
                bp->ignore--;
            } else {
                bp_stop = 1;
                if (bp->temporary) temp_num = bp->num;
            }
        }

        if (bp_stop || step_hit) {
            if (temp_num >= 0) dbg_remove_bp(temp_num);
            dbg_step_drop(ks);
            dbg.state = DBG_STOPPED;
            dbg_print_location(cf);
            dbg_prompt(ks, cf);
            dbg.state = DBG_RUNNING;
        }
    }

    /*
     * DBG_STOPPED here means another G owns the prompt: it holds dbg.lock
     * across the command loop, so reaching this point means it continued.
     */

    pthread_mutex_unlock(&dbg.lock);
}

#ifdef __cplusplus
}
#endif
