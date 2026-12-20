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
#include "modobj.h"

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

/* register a breakpoint at pc (already resolved); one record per pc */
static void dbg_add_bp(ModuleObject *m, uint32_t pc)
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
    printf("breakpoint %d at %s:%u in %s()\n", bp.num, bp.filename, bp.lineno,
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

/* 'l': list the source around the current line, 5 lines of context each side */
static void dbg_list_source(CallFrame *cf)
{
    ModuleObject *m = (ModuleObject *)cf->module;
    LineInfo *li = find_lineinfo(&m->lineinfos, cf->pc);
    if (!li) {
        printf("no line info\n");
        return;
    }

    FILE *fp = fopen(li->filename, "r");
    if (!fp) {
        printf("cannot open source file '%s'\n", li->filename);
        return;
    }

    int lo = li->lineno - 5;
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
            if (n == (int)li->lineno) mark = "->";
            printf("%4d %s %s\n", n, mark, buf);
        }
        n++;
    }

    fclose(fp);
}

/*
 * 'bt': the koala call stack of the current G, frame #0 is the stopped one.
 * The debug profile has no inline/tail-call, frames are 1:1 with source calls.
 */
static void dbg_backtrace(KoalaState *ks)
{
    int n = 0;
    for (CallFrame *cf = ks->cf; cf; cf = cf->back) {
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
static void dbg_cmd_b(CallFrame *cf, const char *arg)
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

        dbg_add_bp(m, (uint32_t)pc);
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
                dbg_add_bp(m, pc);
                return;
            }

            BpQuery bq = { .name = lhs, .line = line, .skip = m };
            kl_foreach_module(dbg_bp_query_visit, &bq);
            if (bq.hit) {
                dbg_add_bp(bq.hit, bq.pc);
                return;
            }

            ModuleObject *mo = dbg_find_module(lhs, 1);
            if (mo) {
                int found = dbg_find_line_pc(mo, NULL, line);
                if (found >= 0) {
                    dbg_add_bp(mo, (uint32_t)found);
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

        dbg_add_bp(mo, pc);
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

    dbg_add_bp(target, pc);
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
    Breakpoint *bps = VECTOR_ITEMS(&dbg.bps, Breakpoint);
    int n = vector_size(&dbg.bps);
    for (int i = 0; i < n; i++) {
        if (bps[i].num == num) {
            vector_remove(&dbg.bps, i, NULL);
            printf("deleted breakpoint %d\n", num);
            return;
        }
    }

    printf("no breakpoint %d\n", num);
}

/* 'cl': delete all breakpoints */
static void dbg_cmd_cl(void)
{
    vector_clear(&dbg.bps);
    printf("deleted all breakpoints\n");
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

    TValue *saved_top = ks->stack_top;
    ks->stack_top = cf->locals + cf->nlocals;

    Formatter *fmt = kl_new_formatter(64);
    TValue args[] = { *val, obj_value(fmt) };

    dbg.eval_tid = pthread_self();
    dbg.in_eval = 1;
    TValue ret = kl_call_slot(args, 2, SLOT_FMT);
    dbg.in_eval = 0;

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
            dbg_list_source(sel);
            continue;
        }

        if (!strcmp(cmd, "bt") || !strcmp(cmd, "where")) {
            dbg_backtrace(ks);
            continue;
        }

        if (!strcmp(cmd, "b") || !strcmp(cmd, "break")) {
            dbg_cmd_b(sel, arg);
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

void kl_debug_at_insn(KoalaState *ks, CallFrame *cf)
{
    /*
     * 'p' evaluation re-enters the interpreter: never debug the debugger.
     * Only the evaluating thread fast-returns (it holds lock; a yield inside
     * the evaluated code may schedule another G on the same thread, which
     * must not self-deadlock either). Gs on other threads fall through and
     * block on lock below, keeping the program frozen during evaluation.
     */
    if (dbg.in_eval && pthread_equal(pthread_self(), dbg.eval_tid)) return;

    /*
     * debug profile only: taking the lock at every insn keeps all debugger
     * state inside the context (the VM structs carry none) and serializes
     * the prompt owner against the other Gs
     */
    pthread_mutex_lock(&dbg.lock);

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
                dbg_cmd_loop(ks, cf);
                dbg.state = DBG_RUNNING;
            }
        }
    } else if (dbg.state == DBG_RUNNING) {
        ModuleObject *m = (ModuleObject *)cf->module;
        Breakpoint *bp = dbg_bp_at(m, cf->pc);
        int step_hit = dbg_step_check(ks, cf);

        if (bp || step_hit) {
            if (bp) bp->hits++;
            dbg_step_drop(ks);
            dbg.state = DBG_STOPPED;
            dbg_print_location(cf);
            dbg_cmd_loop(ks, cf);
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
