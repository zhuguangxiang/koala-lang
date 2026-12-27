/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#include <errno.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

int str_sep(char **str, char ch, char **out)
{
    if (str == NULL || *str == NULL) return 0;

    char *s = *str;
    int count = 0;
    while (*s) {
        if (*s == ch) {
            *out = *str;
            *str = s + 1;
            return count;
        }
        s++;
        count++;
    }
    *out = *str;
    *str = NULL;
    return count;
}

int64_t str_to_int(const char *buf, size_t len, int base, int *ok)
{
    *ok = 0;
    if (len == 0) return 0;

    // must copy to null-terminated buffer
    char tmp[256];
    if (len >= sizeof(tmp)) return 0; // too long
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    char *endptr = NULL;
    errno = 0;

    /* strtoll accepts an optional 0x/0X prefix when base is 16 */
    int64_t val = strtoll(tmp, &endptr, base);

    // strict mode: must consume all characters
    if (endptr != tmp + len) return 0;

    // overflow
    if (errno == ERANGE) return 0;

    *ok = 1;
    return val;
}

double str_to_float(const char *buf, size_t len, int *ok)
{
    *ok = 0;
    if (len == 0) return 0.0;

    char tmp[256];
    if (len >= sizeof(tmp)) return 0.0;
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    char *endptr = NULL;
    errno = 0;

    double val = strtod(tmp, &endptr);

    // strict mode: must consume all characters
    if (endptr != tmp + len) return 0.0;

    // reject inf/nan
    if (!isfinite(val)) return 0.0;

    // overflow
    if (errno == ERANGE) return 0.0;

    *ok = 1;
    return val;
}

bool match_suffix(const char *name, const char *suffix)
{
    if (!name || !suffix) return false;

    size_t name_len = strlen(name);
    size_t suf_len = strlen(suffix);

    // name is shorter, return false directly
    if (name_len < suf_len) return false;

    return !memcmp(name + (name_len - suf_len), suffix, suf_len);
}

bool match_prefix(const char *name, const char *prefix)
{
    if (!name || !prefix) return false;

    size_t pre_len = strlen(prefix);

    // name is shorter, return false directly
    if (strlen(name) < pre_len) return false;

    return !memcmp(name, prefix, pre_len);
}

#ifdef __cplusplus
}
#endif
