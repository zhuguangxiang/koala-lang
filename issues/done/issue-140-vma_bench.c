/* Standalone replica of koala kl_region_new layouts, for VMA/RSS accounting.
 * modes: old (mprotect guard) | patch (fence + unmapped hole) | madv (MADV_GUARD_INSTALL)
 * usage: vma_bench <mode> <N> [touch] [holefill]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <sys/wait.h>

#ifndef MADV_GUARD_INSTALL
#define MADV_GUARD_INSTALL 102
#endif

static size_t page, c_size = 8UL << 20, vm_size = 2UL << 20;

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void report(const char *tag)
{
    long vmas = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    while (fgets(line, sizeof(line), f)) vmas++;
    fclose(f);
    long rss = -1, vsz = -1, pte = -1;
    f = fopen("/proc/self/status", "r");
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "VmRSS:", 6)) sscanf(line + 6, "%ld", &rss);
        if (!strncmp(line, "VmSize:", 7)) sscanf(line + 7, "%ld", &vsz);
        if (!strncmp(line, "VmPTE:", 6)) sscanf(line + 6, "%ld", &pte);
    }
    fclose(f);
    printf("[%s] VMAs=%ld VmSize=%ld kB VmRSS=%ld kB VmPTE=%ld kB\n", tag, vmas, vsz, rss, pte);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s old|patch|madv N [touch] [holefill]\n", argv[0]); return 2; }
    const char *mode = argv[1];
    long n = atol(argv[2]);
    int touch = 0, holefill = 0, interleave = 0, faulttest = 0;
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "touch")) touch = 1;
        if (!strcmp(argv[i], "holefill")) holefill = 1;
        if (!strcmp(argv[i], "interleave")) interleave = 1;
        if (!strcmp(argv[i], "faulttest")) faulttest = 1;
    }
    page = (size_t)sysconf(_SC_PAGESIZE);
    size_t guard;
    if (!strcmp(mode, "patch")) guard = 2 * page;
    else guard = page;
    size_t total = guard + c_size + vm_size;

    char **los = malloc((size_t)n * sizeof(char *));
    report("baseline");
    double t0 = now();
    long i;
    for (i = 0; i < n; i++) {
        char *p = mmap(NULL, total, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
        if (p == MAP_FAILED) { printf("mmap failed at i=%ld: ", i); perror(""); break; }
        if (!strcmp(mode, "old")) {
            if (mprotect(p, page, PROT_NONE)) { printf("mprotect failed at i=%ld\n", i); break; }
        } else if (!strcmp(mode, "patch")) {
            munmap(p + page, page);
        } else {
            if (madvise(p, page, MADV_GUARD_INSTALL)) { printf("MADV_GUARD_INSTALL failed at i=%ld: ", i); perror(""); break; }
        }
        if (touch) {
            /* simulate a live G: one C-stack page near mid, one VM-stack page at base */
            volatile char *c = p + guard + c_size - page;
            volatile char *v = p + guard + c_size;
            *c = 1;
            *v = 1;
        }
        los[i] = p;
        if (interleave) {
            /* an unrelated small allocation kept alive between two G creations */
            mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        }
    }
    double t1 = now();
    printf("mode=%s requested=%ld created=%ld time=%.2fs (%.2f us/region)\n",
           mode, n, i, t1 - t0, (t1 - t0) * 1e6 / (i ? i : 1));
    report("after-alloc");

    long first_filled = -1;
    if (holefill && !strcmp(mode, "patch")) {
        /* can an unrelated 1-page mmap land inside a guard hole? */
        long filled = 0, probes = 200;
        for (long k = 0; k < probes; k++) {
            char *q = mmap(NULL, page, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (q == MAP_FAILED) break;
            for (long j = 0; j < i; j++) {
                if (q == los[j] + page) {
                    filled++;
                    if (first_filled < 0) first_filled = j;
                    break;
                }
            }
            /* keep the probe mapped so it keeps occupying the hole */
        }
        printf("holefill: %ld/%ld single-page mmaps landed INSIDE guard holes\n", filled, probes);
        report("after-holefill");
    }
    if (faulttest && i > 0) {
        /* does touching the guard page actually kill the process? */
        pid_t pid = fork();
        if (pid == 0) {
            long victim = i / 2;
            if (first_filled >= 0) victim = first_filled;
            char *g = los[victim];
            if (!strcmp(mode, "patch")) g += page; /* the hole */
            volatile char *q = g;
            *q = 1;
            _exit(0); /* not reached if guard works */
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFSIGNALED(st)) printf("faulttest: guard works, child killed by signal %d\n", WTERMSIG(st));
        else printf("faulttest: GUARD FAILED, child exited %d (write succeeded!)\n", WEXITSTATUS(st));
    }
    return 0;
}
