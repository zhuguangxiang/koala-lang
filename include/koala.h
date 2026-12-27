/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_H_
#define _KOALA_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Process exit status of the koala driver (issue-8 / issue-60):
 * 0 on success; sys.exit(code) passes code through unchanged;
 * 255 on usage, compile (koalac) or module-load failure;
 * the classes below tell uncaught runtime errors apart.
 */
#define KL_EXIT_INIT_ERROR 254  /* uncaught error in top-level code (__init__) */
#define KL_EXIT_MAIN_ERROR 253  /* uncaught error in main() */
#define KL_EXIT_TEST_FAILED 252 /* failed --test cases */

void koala_initialize(void);
int koala_run_file(char *path);
int koala_test_file(char *path);
void koala_finalize(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_H_ */
