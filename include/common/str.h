/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_STR_H_
#define _KOALA_STR_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* string split */
int str_sep(char **str, char ch, char **out);

/* string to int64, parsed in `base` (2-36); 0x prefix accepted for base 16 */
int64_t str_to_int(const char *buf, size_t len, int base, int *ok);

/* string to float64 */
double str_to_float(const char *buf, size_t len, int *ok);

bool match_suffix(const char *name, const char *suffix);

bool match_prefix(const char *name, const char *prefix);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_STR_H_ */
