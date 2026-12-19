/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_ARGS_H_
#define _KOALA_ARGS_H_

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_PATH_LEN 1024

typedef struct KoalaOptions {
    int compile_only;                 // -c
    int enable_ssa;                   // --ssa
    int enable_int_trap;              // --int-trap
    int enable_float_trap;            // --float-trap
    int test_mode;                    // --test
    int strip_lineinfo;               // --strip-lineinfo
    int disable_inline;               // --no-inline
    int disable_jit;                  // --no-jit
    int debug;                        // --debug
    int fast_exit;                    // --fast-exit
    int enable_domtree;               // --domtree
    int enable_unroll;                // --unroll
    int enable_recursive_self_inline; // --recursive-self-inline
    char *dump;                       // --dump=<list>
    const char *output;               // -o <file>
    const char *input;                // input file, "-" for stdin
    const char *eval_code;            // -e <code>
    char pkg_name[MAX_PATH_LEN];      // --package-name=<name>
    char argc;
    char **argv;
} KoalaOptions;

int kl_parse_args(int argc, char *argv[]);

void kl_free_args(void);

KoalaOptions *kl_get_cmd_opt(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_ARGS_H_ */
