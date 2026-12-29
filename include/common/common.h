/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_COMMON_H_
#define _KOALA_COMMON_H_

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Get the min(max) one of the two numbers */
#define MIN(a, b) ((a) > (b) ? (b) : (a))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* Get the aligned value */
#define ALIGN(x, n) (((x) + (n) - 1) & ~((n) - 1))

/* Get the aligned pointer size */
#define ALIGN_PTR(x) ALIGN(x, sizeof(uintptr_t))

/* Get the number of elements in an array */
#define COUNT_OF(arr) ((int)(sizeof(arr) / sizeof((arr)[0])))

/* pointer to integer */
#define PTR2INT(p) ((int)(uintptr_t)(p))

/* integer to pointer */
#define INT2PTR(i) ((void *)(uintptr_t)(i))

/* clang-format off */

/* endian check */
#define CHECK_BIG_ENDIAN ({ int _i = 1; !*((char *)&_i); })

/*
 * Get the 'type' pointer from the pointer to `member`
 * which is embedded inside the 'type'
 */
#define CONTAINER_OF(ptr, type, member) ({ \
    const typeof(((type *)0)->member) *__mptr = (ptr); \
    (type *)((char *)__mptr - offsetof(type, member)); \
})

#define PTR_SIZE sizeof(void *)
#define OBJ_SIZE(ptr) sizeof(*ptr)

#define UNUSED(expr) do { (void)(expr); } while (0)

#ifndef NDEBUG
#define UNREACHABLE() do { \
    fprintf(stderr, "%s:%d: Why goes here?\n", __FILE_NAME__, __LINE__); \
    abort(); \
} while (0)
#else
#define UNREACHABLE() __builtin_unreachable()
#endif

#define NYI() do { \
    fprintf(stderr, "%s:%d: Not Yet Implemented\n", __FILE_NAME__, __LINE__); \
    abort(); \
} while (0)

/* clang-format on */

#ifndef NDEBUG
#define ASSERT(x) assert(x)
#else
#define ASSERT(x) ((void)(0))
#endif

/* clang-format off */

#define FFS(x) ({ int v = __builtin_ffs(x); ASSERT(v >= 0); v; })

#define panic(fmt, ...) do { \
    if (isatty(fileno(stderr))) { \
        fprintf(stderr, "\x1b[31mpanic:\x1b[0m " fmt "\n", ##__VA_ARGS__); \
    } else { \
        fprintf(stderr, "panic: " fmt "\n", ##__VA_ARGS__); \
    } \
    abort(); \
} while (0)

#define print_error(fmt, ...) do { \
    if (isatty(fileno(stdout))) { \
        printf("\x1b[31merror:\x1b[0m " fmt "\n", ##__VA_ARGS__); \
    } else { \
        printf("error: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

/* clang-format on */

static inline double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

#if defined(__GNUC__) || defined(__clang__)
#define likely(x)   __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#else
#define likely(x)   (x)
#define unlikely(x) (x)
#endif

#define BOLD_SEQ     "\033[1m"
#define COLOR_RED    "\x1b[31m"
#define COLOR_GREEN  "\x1b[32m"
#define COLOR_YELLOW "\x1b[33m"
#define COLOR_RESET  "\x1b[0m"

#define BOLD(x)      BOLD_SEQ x COLOR_RESET
#define ERROR_PREFIX BOLD_SEQ COLOR_RED "error: " COLOR_RESET
#define WARN_PREFIX  BOLD_SEQ COLOR_YELLOW "warning: " COLOR_RESET

/*
 * ANSI styling is for terminals only: redirected logs and pipes get
 * plain text. The tty-ness of stdout cannot change during a run, so
 * the check is cached after the first call.
 */
static inline int kl_stdout_is_tty(void)
{
    static int cached = -1;
    if (cached < 0) {
        cached = isatty(STDOUT_FILENO);
    }
    return cached;
}

/* runtime-selected pieces of the diagnostic prefixes above */
static inline const char *kl_bold_seq(void)
{
    if (kl_stdout_is_tty()) return BOLD_SEQ;
    return "";
}

static inline const char *kl_color_reset(void)
{
    if (kl_stdout_is_tty()) return COLOR_RESET;
    return "";
}

static inline const char *kl_error_prefix(void)
{
    if (kl_stdout_is_tty()) return ERROR_PREFIX;
    return "error: ";
}

static inline const char *kl_warn_prefix(void)
{
    if (kl_stdout_is_tty()) return WARN_PREFIX;
    return "warning: ";
}

#define INT12_MIN  (-2048)
#define INT12_MAX  (2047)
#define UINT12_MAX (4095u)

#ifndef KOALA_EXPORT
#if defined(_WIN32)
#define KOALA_EXPORT __declspec(dllexport)
#else
#define KOALA_EXPORT __attribute__((visibility("default")))
#endif
#endif

/*
 * Mark a thread-local accessor: it must stay a real out-of-line call.
 * The compiler assumes a function runs on one pthread, so an inlined TLS
 * read lets it cache the TLS address across opaque calls; a G may resume
 * on another pthread after a context switch, so every access must re-read
 * the thread pointer. noipa additionally stops GCC from deducing purity
 * and CSE-ing two calls inside one TU (clang lacks noipa; noinline is
 * enough there).
 */
#ifndef KOALA_NOINLINE_TLS
#if defined(__clang__)
#define KOALA_NOINLINE_TLS __attribute__((noinline))
#elif defined(__GNUC__) && __GNUC__ >= 8
#define KOALA_NOINLINE_TLS __attribute__((noinline, noipa))
#else
#define KOALA_NOINLINE_TLS __attribute__((noinline))
#endif
#endif

// A none-zero-terminated string
typedef struct nstr {
    char *data;
    size_t len;
} nstr_t;

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_COMMON_H_ */
