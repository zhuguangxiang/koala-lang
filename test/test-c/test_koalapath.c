/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <limits.h>
#include <string.h>
#include <unistd.h>
#include "koalapath.h"
#include "testhelp.h"

static char exe_dir[PATH_MAX];

/* the module resolves the same path; the expectations are built from it */
static void resolve_exe_dir(void)
{
    ssize_t n = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);
    if (n <= 0) {
        printf("cannot resolve /proc/self/exe\n");
        exit(1);
    }
    exe_dir[n] = '\0';
    char *slash = strrchr(exe_dir, '/');
    if (!slash) {
        printf("no '/' in /proc/self/exe\n");
        exit(1);
    }
    *slash = '\0';
}

/* run the setup with `input` (NULL = unset) and expect the normalized `user`
 * entries (each ending with '/', the whole string ending with ':' or empty)
 * followed by the three defaults */
static int setup_is(const char *input, const char *user)
{
    if (input) {
        setenv("KOALA_PATH", input, 1);
    } else {
        unsetenv("KOALA_PATH");
    }
    koala_setup_default_path();

    char want[PATH_MAX * 3];
    snprintf(want, sizeof(want), "%s./:%s/../lib/:%s/../lib/third-packages/", user, exe_dir,
             exe_dir);
    const char *got = getenv("KOALA_PATH");
    if (!got) return 0;
    return strcmp(got, want) == 0;
}

int koalapathTest(void)
{
    resolve_exe_dir();

    /* ---------- defaults ---------- */
    test_cond("No KOALA_PATH: ./ and the two lib dirs", setup_is(NULL, ""));
    test_cond("Empty KOALA_PATH acts like unset", setup_is("", ""));
    test_cond("Only separators are dropped", setup_is(":::", ""));

    /* ---------- duplicates ---------- */
    test_cond("Duplicate user entries collapse", setup_is("/tmp/a:/tmp/a", "/tmp/a/:"));
    test_cond("An entry equals itself with a trailing '/'",
              setup_is("/tmp/a:/tmp/a/", "/tmp/a/:"));
    test_cond("The first spelling wins", setup_is("/tmp/a/:/tmp/a", "/tmp/a/:"));
    test_cond("User '.' dedups against the default './'", setup_is(".", ""));
    test_cond("User './' dedups against the default './'", setup_is("./", ""));

    /* ---------- empty entries ---------- */
    test_cond("Leading, trailing and double ':' are dropped",
              setup_is(":/tmp/b::/tmp/c/:", "/tmp/b/:/tmp/c/:"));

    /* ---------- koala hands its result down to koalac ---------- */
    unsetenv("KOALA_PATH");
    koala_setup_default_path();
    char first[PATH_MAX * 3];
    snprintf(first, sizeof(first), "%s", getenv("KOALA_PATH"));
    koala_setup_default_path();
    test_cond("A second pass is idempotent (koala -> koalac)",
              strcmp(getenv("KOALA_PATH"), first) == 0);

    /* a default dir already in the user list keeps its place, not appended */
    char input[PATH_MAX + 16];
    snprintf(input, sizeof(input), "%s/../lib", exe_dir);
    setenv("KOALA_PATH", input, 1);
    koala_setup_default_path();
    char want[PATH_MAX * 3];
    snprintf(want, sizeof(want), "%s/../lib/:./:%s/../lib/third-packages/", exe_dir, exe_dir);
    test_cond("A default dir in the user list is not appended again",
              strcmp(getenv("KOALA_PATH"), want) == 0);

    test_report();
    return 0;
}

int main(void) { return koalapathTest(); }