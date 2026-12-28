/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <dirent.h>
#include <getopt.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include "atom.h"
#include "cgen.h"
#include "cmd.h"
#include "domtree.h"
#include "escape.h"
#include "sroa.h"
#include "isel.h"
#include "koalapath.h"
#include "log.h"
#include "lsra.h"
#include "opt.h"
#include "parser.h"
#include "version.h"

static char output[MAX_PATH_LEN + 8];
static char input[MAX_PATH_LEN];
// name shown in errors and line info instead of the input path, e.g. "<stdin>"
static char *display_name;

CompileOptions cmd_opt;

static void usage(void)
{
    printf(
        "\nUsage: koalac [<options>] <package>|<file.kl>\n\n"
        "options:\n"
        "  -o <file>            Place the output into <file>.\n"
        "  -g                   Generate debug information.\n"
        "  --irgen              Enable IR generation stage.\n"
        "  --ssa                Enable SSA construction (exclusive with --opt and -g).\n"
        "  --inline             Inline small functions of the current module.\n"
        "  --unroll             Unroll small counted loops (needs --opt).\n"
        "  --rsi                Inline direct self-recursive calls (needs --opt).\n"
        "  --opt                Enable optimization passes (default).\n"
        "  --isel               Enable instruction selection stage.\n"
        "  --lsra               Enable linear scan register allocator.\n"
        "  --cgen               Enable code generation stage.\n"
        "  --fusion             Enable fusion optimization passes.\n"
        "  --tail-call          Enable tail call optimization.\n"
        "  --enable-escape      Run escape analysis (no-op under -g).\n"
        "  --build-stdlib       Build the Koala standard library.\n"
        "  --write-klc          Write the compiled output to a .klc file.\n"
        "  --int-trap           Enable trap checking for integer cast.\n"
        "  --float-trap         Enable trap checking for float cast.\n"
        "  --dump=<list>        Dump internal information.\n"
        "                       <list> is a comma-separated list of:\n"
        "                           no-opt-ir - dump no-opt IR\n"
        "                           inline-ir - IR after generic specialization and inlining\n"
        "                           ssa       - dump SSA IR\n"
        "                           ir        - optimized IR (after opt passes)\n"
        "                           domtree   - dominator tree info\n"
        "                           unroll-ir - IR after loop unrolling\n"
        "                           rsi-ir    - IR after recursive self inlining\n"
        "                           lir       - LIR (after isel/regalloc)\n"
        "                           vreg      - dump virtual register info\n"
        "                           code      - codegen output\n"
        "                           itable    - dump interface table\n"
        "                           locals    - dump local name table (debug profile)\n"
        "                           escape    - escape analysis verdicts (needs --enable-escape)\n"
        "                           sroa-ir   - IR after scalar replacement (needs --enable-escape)\n"
        "                           all       - dump all stages\n"
        "  --display-name=<name>\n"
        "                       Name of a single source file in errors and line info.\n"
        "  --package-name       Specify the package name.\n"
        "  --strip-lineinfo     Strip line information from the output.\n"
        "  -v, --version        Print koalac version.\n"
        "  -h, --help           Print this message.\n"
        "\n");

    printf(
        "Environment variables:\n"
        "  KOALA_HOME  Koala installation directory.\n"
        "              Used as the default package search path.\n"
        "  KOALA_PATH  ':' separated list of directories for searching packages.\n"
        "              Defaults are appended: ./, <exe-dir>/../lib/ and\n"
        "              <exe-dir>/../lib/third-packages/.\n"
        "\n");
}

static void version(void)
{
    printf("koalac %s (build: %d) (%s, %s)\n", KOALA_VERSION_STRING, KOALA_BUILD_NUMBER, __DATE__,
           __TIME__);

    struct utsname sysinfo;
    if (!uname(&sysinfo)) {
#if defined(__clang__)
        printf("[clang %d.%d.%d on %s/%s]\r\n", __clang_major__, __clang_minor__,
               __clang_patchlevel__, sysinfo.sysname, sysinfo.machine);
#elif defined(__GNUC__)
        printf("[gcc %d.%d.%d on %s/%s]\r\n", __GNUC__, __GNUC_MINOR__, __GNUC_PATCHLEVEL__,
               sysinfo.sysname, sysinfo.machine);
#elif defined(_MSC_VER)
        printf("[msvc %d on %s/%s]\r\n", _MSC_VER, sysinfo.sysname, sysinfo.machine);
#else
        printf("[unknown compiler on %s/%s]\r\n", sysinfo.sysname, sysinfo.machine);
#endif
    }
}

static void save_path(const char *path, char *dst)
{
    const char *slash = path + strlen(path);
    /* remove trailing slashes */
    while (*--slash == '/');
    int len = slash - path + 1;

    if (len >= MAX_PATH_LEN) {
        printf("too long path.");
        usage();
        exit(0);
    }

    memcpy(dst, path, len);
}

static DumpFlags parse_dump_flags(const char *s)
{
    DumpFlags flags = DUMP_NONE;

    char buf[128];
    strncpy(buf, s, sizeof(buf));
    buf[sizeof(buf) - 1] = 0;

    char *tok = strtok(buf, ",");
    while (tok) {
        if (str_equal(tok, "no-opt-ir"))
            flags |= DUMP_NO_OPT_IR;
        else if (str_equal(tok, "inline-ir"))
            flags |= DUMP_INLINE_IR;
        else if (str_equal(tok, "ssa"))
            flags |= DUMP_SSA_IR;
        else if (str_equal(tok, "ir"))
            flags |= DUMP_IR;
        else if (str_equal(tok, "domtree"))
            flags |= DUMP_DOMTREE;
        else if (str_equal(tok, "unroll-ir"))
            flags |= DUMP_UNROLL_IR;
        else if (str_equal(tok, "rsi-ir"))
            flags |= DUMP_RSI_IR;
        else if (str_equal(tok, "lir"))
            flags |= DUMP_LIR;
        else if (str_equal(tok, "vreg"))
            flags |= DUMP_VREG;
        else if (str_equal(tok, "code"))
            flags |= DUMP_CODE;
        else if (str_equal(tok, "itable"))
            flags |= DUMP_ITABLE;
        else if (str_equal(tok, "locals"))
            flags |= DUMP_LOCALS;
        else if (str_equal(tok, "escape"))
            flags |= DUMP_ESCAPE;
        else if (str_equal(tok, "sroa-ir"))
            flags |= DUMP_SROA_IR;
        else if (str_equal(tok, "all"))
            flags |= DUMP_ALL;

        tok = strtok(NULL, ",");
    }

    return flags;
}

static void save_pkg_path(CompileOptions *opt, const char *path)
{
    if (strlen(path) >= MAX_PATH_LEN) {
        printf("too long path.");
        usage();
        exit(0);
    }
    strncpy(opt->pkg_path, path, MAX_PATH_LEN);
    opt->pkg_path[MAX_PATH_LEN - 1] = 0;
}

/* ssa and opt: exactly one on */
static void select_opt_pipeline(void)
{
    /* --ssa conflicts with --opt and with -g */
    if (cmd_opt.enable_ssa && (cmd_opt.enable_opt || cmd_opt.enable_debug_info)) {
        fprintf(stderr, "koalac: --ssa conflicts with --opt and -g\n");
        exit(1);
    }

    /* -g always uses the traditional opt pipeline */
    if (cmd_opt.enable_debug_info) {
        ASSERT(cmd_opt.enable_ssa == 0);
        cmd_opt.enable_opt = 1;
        return;
    }

    if (cmd_opt.enable_ssa) {
        cmd_opt.enable_opt = 0;
    } else {
        cmd_opt.enable_opt = 1;
    }
}

static void parse_command(int argc, char *argv[])
{
    extern char *optarg;
    extern int optind;
    struct option options[] = {
        { "version", no_argument, NULL, 'v' },
        { "help", no_argument, NULL, 'h' },
        { "irgen", no_argument, 0, 1 },
        { "opt", no_argument, 0, 2 },
        { "isel", no_argument, 0, 3 },
        { "lsra", no_argument, 0, 4 },
        { "cgen", no_argument, 0, 5 },
        { "fusion", no_argument, 0, 6 },
        { "tail-call", no_argument, 0, 7 },
        { "build-stdlib", no_argument, 0, 8 },
        { "write-klc", no_argument, 0, 9 },
        { "dump", required_argument, 0, 10 },
        { "int-trap", no_argument, 0, 11 },
        { "float-trap", no_argument, 0, 12 },
        { "package-name", required_argument, 0, 13 },
        { "ssa", no_argument, 0, 14 },
        { "strip-lineinfo", no_argument, 0, 15 },
        { "inline", no_argument, 0, 16 },
        { "unroll", no_argument, 0, 18 },
        { "rsi", no_argument, 0, 19 },
        { "display-name", required_argument, 0, 20 },
        { "enable-escape", no_argument, 0, 21 },
        { NULL, 0, NULL, 0 },
    };

    optind = 1;

    int opt_id;
    int long_index;

    while ((opt_id = getopt_long(argc, argv, "o:vhg", options, &long_index)) != -1) {
        switch (opt_id) {
            case 1:
                cmd_opt.enable_genir = 1;
                break;

            case 2:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_opt = 1;
                break;

            case 3:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_isel = 1;
                break;

            case 4:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_isel = 1;
                cmd_opt.enable_lsra = 1;
                break;

            case 5:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_isel = 1;
                cmd_opt.enable_lsra = 1;
                cmd_opt.enable_cgen = 1;
                break;

            case 6:
                cmd_opt.enable_fusion = 1;
                break;

            case 7:
                cmd_opt.enable_tail_call = 1;
                break;

            case 8:
                cmd_opt.build_stdlib = 1;
                break;

            /*
             * --write-klc implies the full codegen pipeline (same as --cgen):
             * a klc written without bytecode loads as an empty module and
             * runs silently (issue-148).
             */
            case 9:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_isel = 1;
                cmd_opt.enable_lsra = 1;
                cmd_opt.enable_cgen = 1;
                cmd_opt.enable_write_klc = 1;
                break;

            case 10:
                cmd_opt.dump = parse_dump_flags(optarg);
                break;

            case 11:
                cmd_opt.enable_int_trap = 1;
                break;

            case 12:
                cmd_opt.enable_float_trap = 1;
                break;

            case 13:
                save_pkg_path(&cmd_opt, optarg);
                break;

            case 14:
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_ssa = 1;
                break;

            case 15:
                cmd_opt.strip_lineinfo = 1;
                break;

            case 16:
                cmd_opt.enable_inline = 1;
                break;

            case 18:
                cmd_opt.enable_unroll = 1;
                break;

            case 19:
                cmd_opt.enable_rsi = 1;
                break;

            case 20:
                display_name = optarg;
                break;

            case 21:
                cmd_opt.enable_escape = 1;
                break;

            /*
             * -g: write debug information (local name table). The name -> slot
             * mapping must be stable, so simple RA (no register reuse) is
             * implied; --simple-ra is not exposed on the command line.
             */
            case 'g':
                cmd_opt.enable_genir = 1;
                cmd_opt.enable_isel = 1;
                cmd_opt.enable_simple_ra = 1;
                cmd_opt.enable_debug_info = 1;
                break;

            case 'o': {
                save_path(optarg, output);
                break;
            }

            case 'v':
                version();
                exit(0);
                break;

            case 'h':
                usage();
                exit(0);
                break;

            default:
                printf("Unknown option\n");
                usage();
                exit(0);
                break;
        }
    }

    /* all options are stable now: decide ssa vs opt once */
    select_opt_pipeline();

    if (optind < argc) {
        if (!strcmp(argv[optind], "?")) {
            usage();
            exit(0);
        }
        save_path(argv[optind++], input);
    }

    if (argc <= 1) {
        usage();
        exit(0);
    }

    if (optind < argc) {
        printf("too many <package>|<file>.\n");
        usage();
        exit(0);
    }
}

static int isdotkl(char *filename)
{
    char *dot = strrchr(filename, '.');
    if (dot == NULL || strlen(dot) != 3) return 0;
    if (dot[1] == 'k' && dot[2] == 'l') return 1;
    return 0;
}

static int isdotklc(char *filename)
{
    char *dot = strrchr(filename, '.');
    if (dot == NULL || strlen(dot) != 4) return 0;
    if (dot[1] == 'k' && dot[2] == 'l' && dot[3] == 'c') return 1;
    return 0;
}

static int check_input_file(char *path)
{
    struct stat sb;

    // use stat() to follow symlinks, e.g. `wombat` is installed
    // as a symlink under ~/.local/bin/.
    if (stat(path, &sb)) {
        printf("%s: %s", path, strerror(errno));
        return -1;
    }

    if (!S_ISREG(sb.st_mode)) {
        printf("%s: Not a regular file", path);
        return -1;
    }

    char *slash = strrchr(path, '/');
    char *dot = strrchr(slash ? slash + 1 : path, '.');

    if (dot && strcmp(dot, ".kl") == 0) {
        char *dir = str_ndup(path, dot - path);
        if (!lstat(dir, &sb)) {
            printf("%s: The same name file or directory exist\n", dir);
            mm_free(dir);
            return -1;
        }
        mm_free(dir);
    }

    return 0;
}

static int check_dir(char *path)
{
    struct stat sb;

    if (lstat(path, &sb)) {
        printf("%s: %s", path, strerror(errno));
        return -1;
    }

    if (!S_ISDIR(sb.st_mode)) {
        printf("%s: Not a package directory", path);
        return -1;
    }

    char *end = path + strlen(path) - 1;
    while (*end == '/') --end;
    char *dotkl = str_ndup_ex(path, end - path + 1, ".kl");
    if (!lstat(dotkl, &sb)) {
        printf("%s: The same name file or directory exist", dotkl);
        mm_free(dotkl);
        return -1;
    }

    mm_free(dotkl);
    return 0;
}

static int _path_cmp(const void *a, const void *b)
{
    char *pa = *(char **)a;
    char *pb = *(char **)b;
    return strcmp(pa, pb);
}

static void build_dir(char *path, ParserModule *pm)
{
    DIR *dir = opendir(path);
    if (dir == NULL) {
        fprintf(stderr, "%s: No such file or directory\n", path);
        return;
    }

    char *end = path + strlen(path) - 1;
    while (*end == '/') --end;
    char *prefix = str_ndup(path, end - path + 1);
    size_t prefixlen = strlen(prefix);
    char fullpath[MAX_PATH_LEN] = { 0 };
    char *filename;

    if (prefixlen >= sizeof(fullpath)) {
        fprintf(stderr, "path '%.64s' is too long\n", path);
        return;
    }

    Vector filenames = VECTOR_INIT_PTR;
    struct stat sb;
    struct dirent *dent;
    while ((dent = readdir(dir))) {
        if (!isdotkl(dent->d_name)) continue;

        filename = dent->d_name;
        if (prefixlen + strlen(filename) >= sizeof(fullpath)) {
            fprintf(stderr, "path '%.64s' is too long\n", path);
            continue;
        }

        filename = str_dup(filename);
        vector_push_back(&filenames, &filename);
    }
    closedir(dir);

    vector_sort(&filenames, _path_cmp);

    vector_foreach(filename, &filenames) {
        snprintf(fullpath, sizeof(fullpath) - 1, "%s/%s", prefix, filename);
        if (lstat(fullpath, &sb) || !S_ISREG(sb.st_mode)) continue;
        new_parser_state(pm, fullpath, NULL);
    }

    mm_free(prefix);

    vector_foreach(filename, &filenames) {
        if (!filename) continue;
        mm_free(filename);
    }
    vector_fini(&filenames);
}

static int compile(ParserModule *pm)
{
    struct stat st;
    int is_directory = 0;

    if (stat(input, &st) == 0 && S_ISDIR(st.st_mode)) {
        is_directory = 1;
    }

    if (isdotkl(input) || !is_directory) {
        if (access(input, F_OK) != 0) {
            fprintf(stderr, "koala compile: file '%s' does not exist\n", input);
            return -1;
        }

        // single source file
        if (check_input_file(input)) return -1;

        char *slash = strrchr(input, '/');
        char *dot = strrchr(slash ? slash + 1 : input, '.');

        if (strlen(output) == 0) {
            if (dot) {
                snprintf(output, MAX_PATH_LEN + 7, "%.*s.klc", (int)(dot - input), input);
            } else {
                snprintf(output, MAX_PATH_LEN + 7, "%s.klc", input);
            }
        }

        if (pm->pkg_path == NULL) {
            char *end_ptr = dot ? dot : (input + strlen(input));
            if (slash) {
                pm->pkg_path = str_ndup(slash + 1, end_ptr - (slash + 1));
            } else {
                pm->pkg_path = str_ndup(input, end_ptr - input);
            }
        }
        // printf("Compiling single source file: %s -> %s\n", input, output);
        new_parser_state(pm, input, display_name);
    } else {
        // package directory
        if (check_dir(input)) return -1;

        if (strlen(output) == 0) {
            snprintf(output, MAX_PATH_LEN + 7, "%s.klc", input);
        }

        if (pm->pkg_path == NULL) {
            char *slash = strrchr(input, '/');
            if (slash) {
                pm->pkg_path = str_dup(slash + 1);
            } else {
                pm->pkg_path = str_dup(input);
            }
        }
        build_dir(input, pm);
    }

    int errors = 0;

    ParserState *ps;
    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast_enum_name(ps);
        errors += ps->errors;
    }

    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast_klass_meta(ps);
        errors += ps->errors;
    }

    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast_klass_func_meta(ps);
        errors += ps->errors;
    }

    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast_func_meta(ps);
        errors += ps->errors;
    }

    // class fields after all signatures, their initializers may call any of them
    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast_klass_field_meta(ps);
        errors += ps->errors;
    }

    vector_foreach(ps, &pm->pss) {
        if (!ps) continue;
        kl_parse_ast(ps);
        errors += ps->errors;
    }

    if (errors > 0) {
        errno = -1;
        return -1;
    }

    build_intf_table(pm->stbl);

    if (check_intf_methods(pm) > 0) {
        errno = -1;
        return -1;
    }

    if (genir_enabled()) {
        kl_gen_ir(pm);

        // irgen reports errors too, as a missing return
        vector_foreach(ps, &pm->pss) {
            if (!ps) continue;
            errors += ps->errors;
        }
        if (errors > 0) {
            errno = -1;
            return -1;
        }
    }

    KlrModule *m = pm->m;

    // after irgen, all generic functions are specialized
    if (inline_enabled()) {
        kl_inline(m);
    }

    /*
     * escape analysis (read-only) then scalar replacement of non-escaping objects,
     * right after inline so the verdicts see the inlined bodies, and before the
     * cleanup passes so the slots and constants SROA exposes get folded and
     * SSA-promoted by the regular pipeline
     */
    if (escape_enabled()) {
        kl_escape_pass(m);
        kl_sroa_pass(m);
    }

    if (opt_enabled()) {
        kl_opt_pipeline(m);
    }

    if (ssa_enabled()) {
        kl_ssa_pipeline(m);
    }

    if (isel_enabled()) {
        kl_do_isel(m);
    }

    /* the debug profile prefers simple RA: no register reuse, stable local slots */
    if (simple_ra_enabled()) {
        void kl_do_simple_ra(KlrModule * m);

        int errors = 0;
        if (m) {
            errors = m->errors;
        }

        kl_do_simple_ra(m);

        if (m && m->errors > errors) {
            errno = -1;
            return -1;
        }
    } else if (lsra_enabled()) {
        int errors = m ? m->errors : 0;
        kl_do_lsra(m);
        if (m && m->errors > errors) {
            errno = -1;
            return -1;
        }
    }

    if (cgen_enabled()) {
        kl_do_codegen(m);
    }

    if (write_klc_enabled()) {
        if (m && m->errors > 0) {
            errno = -1;
            return -1;
        }
        write_to_klc(pm);
    }
    return 0;
}

int main(int argc, char *argv[])
{
    parse_command(argc, argv);
    koala_setup_default_path();
    init_atom();
    /* no-op with NOLOG (debug/release); level by KOALAC_LOG_LEVEL */
    init_log("koalac", LOG_TRACE, NULL, 0);

    typespec_init();

    ParserModule module = { 0 };
    module.path = output;
    if (cmd_opt.pkg_path[0]) {
        module.pkg_path = str_dup(cmd_opt.pkg_path);
    }
    vector_init_ptr(&module.links);

    init_const_placeholder();

    int rc;
    if (init_parser(&module)) {
        rc = -1;
    } else {
        rc = compile(&module);
    }

    /*
     * the driver ran codegen, so it also tears the backend state down;
     * no-op when codegen did not run (m or m->mach is NULL)
     */
    kl_fini_codegen(module.m);
    klr_destroy_module(module.m);
    vector_fini(&module.links);

    fini_parser(&module);
    fini_const_placeholder();

    typespec_fini();
    fini_log();
    fini_atom();
    mm_free(module.pkg_path);
    free_alloc_mem();
    return rc;
}
