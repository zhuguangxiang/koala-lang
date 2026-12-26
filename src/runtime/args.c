/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "args.h"
#include <getopt.h>
#include <sys/utsname.h>
#include "common.h"
#include "version.h"

#ifdef __cplusplus
extern "C" {
#endif

static KoalaOptions kl_cmd_opt;

KoalaOptions *kl_get_cmd_opt(void) { return &kl_cmd_opt; }

static void print_usage(const char *prog)
{
    printf(
        "\nUsage: %s [<options>] <package>|<file.kl>|<file.klc>|- [args]\n"
        "       %s [<options>] -e <code> [args]\n"
        "\n"
        "Options:\n"
        "  -                    Read the program from stdin\n"
        "  -e <code>            Run <code> as the program\n"
        "  -c                   Compile only (supports .kl file or directory as module)\n"
        "  -o <file>            Output .klc file\n"
        "  -O, -O1              Enable basic optimizations (default): const/copy prop,\n"
        "                       LVN, DCE, CFG cleanup.\n"
        "  -O2                  Enable SSA-based optimizations: const/copy prop,\n"
        "                       then SSA + SCCP, GVN, LICM, loop unroll.\n"
        "  --no-inline          Do not inline functions (inlined by default; @noline\n"
        "                       keeps a single function/method as a real call).\n"
        "  --no-jit             Run in the interpreter only (JIT enabled by default).\n"
        "  --debug              Source-level debug mode: interpreter only (no JIT),\n"
        "                       no inline/fusion/tail-call, -g line info; -O2 falls\n"
        "                       back to -O1 with a warning.\n"
        "  --test               Enable test mode.\n"
        "  --fast-exit          Skip per-object heap teardown at exit (off by default).\n"
        "  --domtree            Build the dominator tree.\n"
        "  --unroll             Unroll small counted loops (needs --domtree).\n"
        "  --rsi                Inline direct self-recursive calls (needs opt).\n"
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
        "                           all       - dump all stages\n"
        "  --package-name       Specify the package name.\n"
        "  --strip-lineinfo     Strip line information from the output.\n"
        "  -v, --version        Show version information\n"
        "  -h, --help           Show this help message\n",
        prog, prog);

    printf(
        "\nEnvironment variables:\n"
        "  KOALA_HOME  Koala installation directory.\n"
        "              Used as the default package search path.\n"
        "  KOALA_PATH  ':' separated list of directories for searching packages.\n"
        "              Defaults are appended: ./, <exe-dir>/../lib/ and\n"
        "              <exe-dir>/../lib/third-packages/.\n"
        "\n");
}

static void version(void)
{
    /*
     * no __DATE__/__TIME__ here: they embed a fresh timestamp into
     * libkoala.so on every clean rebuild, changing its content sha256 and
     * making wombat rebuild every native package even with zero source
     * changes (issue-gh-137). The git build number already identifies the
     * source state.
     */
    printf("koala %s (build: %d)\n", KOALA_VERSION_STRING, KOALA_BUILD_NUMBER);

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

/**
 * Helper function to run a single getopt_long loop and update KoalaOptions.
 *
 * Returns 0 on success, -1 on error (usage printed, version printed,
 * unknown option, or missing option argument).
 */
static int _parse_args(int argc, char *argv[], const char *optstring,
                       const struct option *long_opts, KoalaOptions *opt)
{
    int c;
    while ((c = getopt_long(argc, argv, optstring, long_opts, NULL)) != -1) {
        switch (c) {
            case 'c':
                opt->compile_only = 1;
                break;
            case 'e':
                opt->eval_code = optarg;
                break;
            case 'o':
                opt->output = optarg;
                break;
            case 'O':
                /*
                 * -O / -O1: traditional optimizations; -O2: SSA optimizations.
                 * The level is an optional attached argument (-O2), so a bare
                 * -O has no optarg and defaults to level 1.
                 */
                if (!optarg || strcmp(optarg, "1") == 0) {
                    opt->optimize = 1;
                } else if (strcmp(optarg, "2") == 0) {
                    opt->optimize = 2;
                } else {
                    fprintf(stderr, "%s: unknown optimization level '-O%s'\n", argv[0], optarg);
                    return -1;
                }
                break;
            case 'h':
                print_usage(argv[0]);
                return -1;
            case 'v':
                version();
                return -1;
            case 1:
                opt->dump = optarg;
                break;
            case 2:
                opt->enable_int_trap = 1;
                break;
            case 3:
                opt->enable_float_trap = 1;
                break;
            case 4:
                strncpy(opt->pkg_name, optarg, MAX_PATH_LEN);
                opt->pkg_name[MAX_PATH_LEN - 1] = 0;
                break;
            case 5:
                opt->test_mode = 1;
                break;
            case 6:
                opt->strip_lineinfo = 1;
                break;
            case 7:
                opt->disable_inline = 1;
                break;
            case 8:
                opt->enable_domtree = 1;
                break;
            case 9:
                opt->enable_unroll = 1;
                break;
            case 10:
                opt->enable_rsi = 1;
                break;
            case 11:
                opt->disable_jit = 1;
                break;
            case 12:
                opt->fast_exit = 1;
                break;
            case 13:
                opt->debug = 1;
                break;
            default:
                return -1;
        }
    }
    return 0;
}

/**
 * Parse the koala command line.
 *
 * Layout:
 *
 *   koala [VM options] <script.kl> [script args] [++ VM options]
 *   koala [VM options] - [script args] [++ VM options]        (stdin)
 *   koala [VM options] -e <code> [script args] [++ VM options]
 *
 * - Stage 1 parses VM options that appear before the script path.
 *   The "+" prefix stops getopt_long at the first non-option, so the
 *   script path is preserved as argv[optind].
 *
 * - Stage 2 scans for the "++" delimiter after the script path. The
 *   delimiter separates script arguments from VM options, analogous to
 *   the "test.kl -- --test-threads 3" convention in cargo / go.
 *
 * - Stage 3 copies the script's arguments into opt->argv BEFORE stage 4
 *   runs. Stage 4 uses plain "co:hv" (no "+") which lets GNU getopt
 *   permute argv in place; copying first keeps the script's argv stable.
 *
 * - Stage 4 parses VM options after "++". Unknown options are an error
 *   here; they never fall through to the script.
 *
 * Examples:
 *
 *   koala --dump=code script.kl --lib
 *       dump=code, script args = ["--lib"]
 *
 *   koala script.kl --lib ++ --dump=code
 *       dump=code, script args = ["--lib"]
 *
 *   koala script.kl --dump=code
 *       dump not set, script args = ["--dump=code"]
 *
 *   koala script.kl ++ --bogus
 *       error, process exits
 */
int kl_parse_args(int argc, char *argv[])
{
    KoalaOptions *opt = &kl_cmd_opt;

    static struct option long_opts[] = {
        { "dump", required_argument, 0, 1 }, { "int-trap", no_argument, 0, 2 },
        { "float-trap", no_argument, 0, 3 }, { "help", no_argument, 0, 'h' },
        { "version", no_argument, 0, 'v' },  { "package-name", required_argument, 0, 4 },
        { "test", no_argument, 0, 5 },       { "strip-lineinfo", no_argument, 0, 6 },
        { "no-inline", no_argument, 0, 7 },  { "domtree", no_argument, 0, 8 },
        { "unroll", no_argument, 0, 9 },     { "rsi", no_argument, 0, 10 },
        { "no-jit", no_argument, 0, 11 },    { "fast-exit", no_argument, 0, 12 },
        { "debug", no_argument, 0, 13 },     { 0, 0, 0, 0 },
    };

    /* Reset getopt internal state */
    optind = 1;

    /*
     * STAGE 1: Parse VM options before the script path.
     * The "+" prefix enforces POSIX mode, stopping right at the script path.
     */
    int res = _parse_args(argc, argv, "+ce:o:O::hv", long_opts, opt);
    if (res != 0) return res;

    /*
     * With -e there is no script path: the code is the program and every
     * following non-option is its argument. Otherwise the first non-option
     * is the script path ("-" for stdin).
     */
    const char *prog_name;
    int args_idx;
    if (opt->eval_code) {
        opt->input = NULL;
        prog_name = "-e";
        args_idx = optind;
    } else {
        if (optind >= argc) {
            print_usage(argv[0]);
            return -1;
        }
        opt->input = argv[optind];
        prog_name = argv[optind];
        args_idx = optind + 1;
    }

    /*
     * STAGE 2: Locate the "++" delimiter after the script path.
     * Anything before it belongs to the script.
     */
    int delimiter_idx = -1;
    for (int i = args_idx; i < argc; i++) {
        if (strcmp(argv[i], "++") == 0) {
            delimiter_idx = i;
            break;
        }
    }

    /*
     * STAGE 3: Copy the script's arguments.
     *
     * Do this before STAGE 4, because STAGE 4 uses plain "co:hv" which
     * permutes argv in place; reading argv after STAGE 4 would see a
     * reordered array. Copying first keeps the script's argv stable.
     *
     * As in Python, script_argv[0] is the script path, "-" for stdin, or
     * "-e" for -e code.
     */
    int script_end = (delimiter_idx != -1) ? delimiter_idx : argc;
    int script_argc = script_end - args_idx + 1;
    char **script_argv = malloc(script_argc * sizeof(char *));
    ASSERT(script_argv);

    script_argv[0] = (char *)prog_name;
    for (int i = 1; i < script_argc; i++) {
        script_argv[i] = argv[args_idx + i - 1];
    }

    /*
     * STAGE 4: Parse VM options after the "++" delimiter.
     * Unknown options are an error here; they do not reach the script.
     */
    if (delimiter_idx != -1) {
        optind = delimiter_idx + 1;
        res = _parse_args(argc, argv, "co:O::hv", long_opts, opt);
        if (res != 0) {
            free(script_argv);
            return res;
        }

        /* Reject leftover positional arguments after "++". */
        if (optind < argc) {
            fprintf(stderr, "%s: unexpected argument '%s' after '++'\n", argv[0], argv[optind]);
            free(script_argv);
            return -1;
        }
    }

    /* Hand the copied script args to the runtime; sys.args() returns all of them. */
    opt->argc = script_argc;
    opt->argv = script_argv;

    return 0;
}

/**
 * Free the memory allocated for the script arguments in the global
 * KoalaOptions structure.
 */
void kl_free_args(void)
{
    KoalaOptions *opt = &kl_cmd_opt;

    if (opt->argv) {
        free(opt->argv);
        opt->argv = NULL;
        opt->argc = 0;
    }
}

#ifdef __cplusplus
}
#endif
