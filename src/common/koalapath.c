/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include "koalapath.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "buffer.h"

// Directory of the running executable, resolved through /proc/self/exe so a
// symlinked binary reports its real location. Returns `buf`, or NULL when it
// cannot be determined.
static char *koala_exe_dir(char *buf, int size)
{
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return NULL;
    buf[n] = '\0';

    char *slash = strrchr(buf, '/');
    if (!slash) return NULL;
    *slash = '\0';
    return buf;
}

// True when `out` already holds the entry `s[0..len)`. Entries in `out` are
// ':'-separated and always end with '/', so an entry without the trailing '/'
// matches a segment one byte longer.
static int path_list_has(Buffer *out, const char *s, size_t len)
{
    const char *base = BUF_STR(*out);
    size_t total = (size_t)BUF_LEN(*out);
    size_t want = len;
    if (s[len - 1] != '/') want = len + 1;

    size_t i = 0;
    while (i < total) {
        size_t j = i;
        while (j < total && base[j] != ':') j++;
        if (j - i == want && memcmp(base + i, s, len) == 0) return 1;
        i = j + 1;
    }
    return 0;
}

// Append one entry, normalized to end with '/', unless `out` already has it:
// koala hands its KOALA_PATH down to koalac, which must not duplicate it.
static void append_path_entry(Buffer *out, const char *s, size_t len)
{
    if (len == 0) return;
    if (path_list_has(out, s, len)) return;
    if (BUF_LEN(*out) > 0) buf_write_char(out, ':');
    buf_write_nstr(out, s, (int)len);
    if (s[len - 1] != '/') buf_write_char(out, '/');
}

// Append each non-empty entry of `list` (a ':'-separated search path) to `out`.
// Empty entries — produced by leading, trailing, or duplicate ':' — are dropped,
// and so are entries already present.
static void append_normalized_path_list(Buffer *out, const char *list)
{
    if (!list) return;

    size_t ulen = strlen(list);
    size_t i = 0;
    while (i <= ulen) {
        size_t j = i;
        while (j < ulen && list[j] != ':') j++;
        append_path_entry(out, list + i, j - i);
        if (j >= ulen) break;
        i = j + 1;
    }
}

// Append `<exe>/<suffix>` as one entry.
static void append_default_dir(Buffer *out, const char *exe, const char *suffix)
{
    BUF(entry);
    buf_write_str(&entry, exe);
    buf_write_str(&entry, suffix);
    append_path_entry(out, BUF_STR(entry), (size_t)BUF_LEN(entry));
    FINI_BUF(entry);
}

void koala_setup_default_path(void)
{
    char exe[PATH_MAX];
    if (!koala_exe_dir(exe, sizeof(exe))) return;

    BUF(path);
    append_normalized_path_list(&path, getenv("KOALA_PATH"));
    append_path_entry(&path, "./", 2);
    append_default_dir(&path, exe, "/../lib/");
    append_default_dir(&path, exe, "/../lib/third-packages/");

    setenv("KOALA_PATH", BUF_STR(path), 1);
    FINI_BUF(path);
}
