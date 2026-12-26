/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "koala.h"
#include <errno.h> // IWYU pragma: keep
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "args.h"
#include "debug.h"
#include "koalapath.h"
#include "str.h"

static int run_cmd(char *argv[])
{
    extern char **environ;

    pid_t pid;
    int rc = posix_spawnp(&pid, "koalac", NULL, NULL, argv, environ);
    if (rc != 0) {
        if (rc == ENOENT) {
            fprintf(stderr, "koala: 'koalac' not found in PATH, check your koala installation\n");
        } else {
            fprintf(stderr, "koala: cannot run 'koalac': %s\n", strerror(rc));
        }
        return -1;
    }

    // wait sub-process
    int status;
    waitpid(pid, &status, 0);

    if (!WIFEXITED(status)) {
        fprintf(stderr, "koala: 'koalac' killed by signal %d\n", WTERMSIG(status));
        return -1;
    }
    return WEXITSTATUS(status);
}

static char *make_temp_klc(void)
{
    const char *dir = "/tmp/koala";
    mkdir(dir, 0700);

    char tmpl[256];
    snprintf(tmpl, sizeof(tmpl), "/tmp/koala/tmp-XXXXXX");

    int fd = mkstemp(tmpl);
    if (fd == -1) return NULL;
    close(fd);

    size_t len = strlen(tmpl) + 5;
    char *path = malloc(len);
    snprintf(path, len, "%s.klc", tmpl);
    return path;
}

static int compile(const char *input, const char *display_name, const char *output,
                   KoalaOptions *opt)
{
    char buf_2[160];
    char buf_name[64];
    char pkg_arg[1024 + 16];
    char *argv[24];
    int n = 0;

    argv[n++] = "koalac";
    argv[n++] = "--cgen";

    /*
     * Debug profile: no fusion/tail-call so frames stay 1:1 with source
     * calls and stepping semantics are clean (see docs/koala_debug.md).
     */
    if (!opt->debug) {
        argv[n++] = "--fusion";
        argv[n++] = "--tail-call";
    } else {
        // In debug mode, do not enable fusion and tail-call optimizations
        argv[n++] = "-g";
    }

    argv[n++] = "--write-klc";

    if (opt->optimize == 0 || opt->optimize == 1) {
        argv[n++] = "--opt";
    } else if (opt->optimize == 2) {
        if (opt->debug) {
            /*
             * The debug profile keeps the traditional pipeline: -O2 falls back
             * to -O1 (--opt) so SSA is not mixed with -g / simple RA / no inline.
             */
            fprintf(stderr, "koala: warning: -O2 ignored in --debug mode\n");
            argv[n++] = "--opt";
        } else {
            // In non-debug mode, -O2 enables SSA-based optimizations
            argv[n++] = "--ssa";
        }
    } else {
        UNREACHABLE();
    }

    if (opt->enable_int_trap) {
        argv[n++] = "--int-trap";
    }

    if (opt->enable_float_trap) {
        argv[n++] = "--float-trap";
    }

    if (opt->strip_lineinfo) {
        argv[n++] = "--strip-lineinfo";
    }

    if (!opt->disable_inline && !opt->debug) {
        argv[n++] = "--inline";
    }

    if (opt->enable_domtree) {
        argv[n++] = "--domtree";
    }

    if (opt->enable_unroll) {
        argv[n++] = "--unroll";
    }

    if (opt->enable_rsi) {
        argv[n++] = "--rsi";
    }

    if (opt->dump) {
        snprintf(buf_2, sizeof(buf_2), "--dump=%s", opt->dump);
        argv[n++] = buf_2;
    }

    if (opt->pkg_name[0]) {
        snprintf(pkg_arg, sizeof(pkg_arg), "--package-name=%s", opt->pkg_name);
        argv[n++] = pkg_arg;
    }

    if (display_name) {
        snprintf(buf_name, sizeof(buf_name), "--display-name=%s", display_name);
        argv[n++] = buf_name;
    }

    argv[n++] = (char *)input;
    argv[n++] = "-o";
    argv[n++] = (char *)output;
    argv[n] = NULL;

    int rc = run_cmd(argv);
    return rc;
}

static int is_directory(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    return S_ISDIR(st.st_mode);
}

static char *default_output_path(const char *input)
{
    size_t len = strlen(input);

    if (is_directory(input)) {
        char *out = malloc(len + 5); // ".klc"
        if (!out) return NULL;
        memcpy(out, input, len);
        strcpy(out + len, ".klc");
        return out;
    }

    if (len < 3 || strcmp(input + len - 3, ".kl") != 0) {
        return NULL;
    }

    char *out = malloc(len + 2); // ".kl" → ".klc"
    if (!out) return NULL;

    memcpy(out, input, len - 3);
    strcpy(out + (len - 3), ".klc");
    return out;
}

static char *normalize_input(const char *input)
{
    size_t len = strlen(input);
    if (len > 4 && !strcmp(input + len - 4, ".klc")) {
        return strdup(input);
    }

    char *out = malloc(len + 5);
    if (!out) return NULL;
    memcpy(out, input, len);
    strcpy(out + len, ".klc");
    return out;
}

static int run_klc(const char *input)
{
    koala_initialize();

    int failure;

    KoalaOptions *opt = kl_get_cmd_opt();
    if (opt->test_mode) {
        failure = koala_test_file((char *)input);
    } else {
        failure = koala_run_file((char *)input);
    }

    koala_finalize();

    return failure;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/*
 * Write the program given by -e <code>, or read from stdin for "-", to a
 * temporary .kl file so it compiles like any other script. Returns the
 * malloc'd path, or NULL on failure.
 */
static char *make_temp_source(const char *code)
{
    mkdir("/tmp/koala", 0700);

    char tmpl[] = "/tmp/koala/src-XXXXXX.kl";
    int fd = mkstemps(tmpl, 3);
    if (fd == -1) return NULL;

    FILE *out = fdopen(fd, "w");
    if (!out) {
        close(fd);
        remove(tmpl);
        return NULL;
    }

    int ok = 1;
    if (code) {
        ok = fputs(code, out) >= 0 && fputc('\n', out) != EOF;
    } else {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
            if (fwrite(buf, 1, n, out) != n) {
                ok = 0;
                break;
            }
        }
        if (ferror(stdin)) ok = 0;
    }

    if (fclose(out) != 0) ok = 0;
    if (!ok) {
        remove(tmpl);
        return NULL;
    }
    return strdup(tmpl);
}

static void remove_temp_source(char *path)
{
    if (!path) return;
    remove(path);
    free(path);
}

static int koala_main(KoalaOptions *opt)
{
    if (opt->debug) {
        if (opt->strip_lineinfo) {
            fprintf(stderr, "koala: --debug cannot be used with --strip-lineinfo\n");
            return -1;
        }

        /* the debugger hooks live in the interpreter dispatch loop */
        opt->disable_jit = 1;
        kl_debug_on = 1;
    }

    const char *input = opt->input;

    // -e <code> or "-" (stdin): the program has no file of its own; like
    // Python, errors and tracebacks name it "<string>" or "<stdin>".
    char *temp_src = NULL;
    const char *display_name = NULL;
    if (opt->eval_code || !strcmp(input, "-")) {
        if (opt->compile_only) {
            fprintf(stderr, "koala: -c cannot be used with -e or -\n");
            return -1;
        }
        temp_src = make_temp_source(opt->eval_code);
        if (!temp_src) {
            fprintf(stderr, "koala: cannot create temp source file\n");
            return -1;
        }
        input = temp_src;
        display_name = opt->eval_code ? "<string>" : "<stdin>";
    }

    // cache hit: if this is a .klc file, run it directly.
    if (match_suffix(input, ".klc")) {
        if (opt->compile_only) {
            fprintf(stderr, "koala: -c cannot be used with .klc\n");
            return -1;
        }

        return run_klc(input);
    }

    // Cache hit: for a .kl input (or a package directory) with no explicit -c
    // if the sibling .klc already exists, run it directly.
    // No freshness check on purpose: input may be a directory, whose mtime
    // does not reflect source content changes.
    // Debug mode always recompiles: the sibling .klc may carry the normal
    // (optimized, inlined) profile without a local-name table.
    if (!opt->compile_only && !temp_src && !opt->debug) {
        char *klc_file = normalize_input(input);
        if (klc_file) {
            if (file_exists(klc_file)) {
                int rc = run_klc(klc_file);
                free(klc_file);
                return rc;
            }
            free(klc_file);
        }
    }

    char *temp = NULL;
    const char *out = opt->output;

    if (!out) {
        if (opt->compile_only) {
            out = default_output_path(input);
            if (!out) {
                fprintf(stderr, "koala: cannot create output path\n");
                return -1;
            }
        } else {
            temp = make_temp_klc();
            if (!temp) {
                fprintf(stderr, "koala: cannot create temp file\n");
                remove_temp_source(temp_src);
                return -1;
            }
            out = temp;
        }
    }

    int rc = compile(input, display_name, out, opt);
    if (rc) {
        if (temp) {
            remove(temp);
            free(temp);
        }
        remove_temp_source(temp_src);
        return rc;
    }

    int ret = 0;

    if (!opt->compile_only) {
        ret = run_klc(out);
    }

    if (temp) {
        remove(temp);
        free(temp);
    }

    remove_temp_source(temp_src);

    return ret;
}

int main(int argc, char *argv[])
{
    koala_setup_default_path();

    int rc = -1;

    if (kl_parse_args(argc, argv) == 0) {
        rc = koala_main(kl_get_cmd_opt());
    }

    kl_free_args();

    return rc;
}
