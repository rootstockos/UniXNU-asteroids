// SPDX-License-Identifier: BSD-2-Clause-Patent
// `profile` against a pretended kernel: the calls it must get, in their order, and one short story of events. Prints the recording.
#include <Foundation/Foundation.h>
#include <sys/sysctl.h>
static int fake_sysctl(int *name, unsigned words, void *old, size_t *size, void *new, size_t new_size);
static int fake_by_name(const char *name, void *old, size_t *size, void *new, size_t new_size);
#define sysctl(...) fake_sysctl(__VA_ARGS__)
#define sysctlbyname(...) fake_by_name(__VA_ARGS__)
#define main live_main
#include "../LiveTool.m"
#undef main
#undef sysctl
#undef sysctlbyname
static char order[4096];
static void note(const char *what, unsigned long long value) { snprintf(order + strlen(order), sizeof order - strlen(order), "%s=%llu ", what, value); }
static uint64_t me;
static bool with_kernel;
static size_t story(struct kd_event *e) {
    mach_timebase_info_data_t base; mach_timebase_info(&base);
    const uint64_t begin = 5000000000ull; size_t n = 0;
    #define AT(us, who, on, what, ...) e[n++] = (struct kd_event){.time = (begin + (uint64_t)((us) * 1000)) * base.denom / base.numer, .thread = (who), .cpu = (on), .code = (what), .arg = {__VA_ARGS__}}
    enum { OTHER = 77, SWITCHED = C_MACH << 24 | M_SCHED << 16, CS = C_PERF << 24 | 2 << 16, UNIX = C_BSD << 24 | M_CALL << 16 };
    AT(0, OTHER, 5, SWITCHED | 6 << 2, me);
    AT(100, OTHER, 5, SWITCHED, 0, me);
    AT(500, OTHER, 6, UNIX | 9 << 2 | 1); AT(600, OTHER, 6, UNIX | 9 << 2 | 2);              // not ours: must be left out
    for (int i = 1; i <= 3; ++i) { AT(i * 1000, me, 5, CS | 5 << 2, 2, 0); AT(i * 1000 + 5, me, 5, CS | 6 << 2, 1, 5); AT(i * 1000 + 6, me, 5, CS | 4 << 2, 11, 12, 13, 14); AT(i * 1000 + 7, me, 5, CS | 4 << 2, 15, 0, 0, 0); }
    AT(3200, me, 5, UNIX | 20 << 2 | 1);
    AT(4000, me, 5, CS | 5 << 2, 2, 3); AT(4001, me, 5, CS | 3 << 2, 101, 102, 101, 0);
    AT(5000, me, 5, CS | 5 << 2, 2, 3); AT(5001, me, 5, CS | 3 << 2, 103, 102, 103, 0);
    AT(5200, me, 5, UNIX | 20 << 2 | 2); AT(5201, me, 5, CS | 6 << 2, 1, 2); AT(5202, me, 5, CS | 4 << 2, 21, 22, 0, 0);
    AT(5300, me, 5, C_MACH << 24 | M_SYNC << 16 | 0x124 << 2 | 1); AT(5310, me, 5, C_MACH << 24 | M_FAULT << 16 | 5 << 2, 0, 4); AT(5350, me, 5, C_MACH << 24 | M_SYNC << 16 | 0x124 << 2 | 2);
    AT(6000, me, 5, SWITCHED, 0, OTHER); AT(6500, OTHER, 5, SWITCHED | 6 << 2, me); AT(7000, OTHER, 6, SWITCHED | 2 << 2, 0, me); AT(10000, me, 6, SWITCHED, 0, OTHER);
    if (with_kernel) return n;
    size_t left = 0;                                                     // without kernel stacks the interrupt notes nothing
    for (size_t i = 0; i < n; ++i) if (e[i].code != (CS | 5 << 2) && e[i].code != (CS | 3 << 2)) e[left++] = e[i];
    return left;
}
static int fake_sysctl(int *name, unsigned words, void *old, size_t *size, void *new, size_t new_size) {
    if (words != 4 || name[0] != CTL_KERN || name[1] != KD_KERN || new || new_size) abort();
    if (name[2] == KD_READTR) { static bool told; const size_t n = told ? 0 : story(old); told = true; *size = n; return 0; }
    if (name[2] == KD_THRMAP) { *(uint64_t *)old = 77; ((int32_t *)old)[2] = 1; strcpy((char *)old + 12, "backboardd"); return 0; }
    if (name[2] == KD_SET_TYPEFILTER) { const uint8_t *f = old; int bits = 0; for (int i = 0; i < 8192; ++i) bits += __builtin_popcount(f[i]); note("filter", *size == 8192 && f[(C_MACH << 8 | M_SCHED) >> 3] & 1 ? bits : 0); return 0; }
    char what[8]; snprintf(what, sizeof what, "kd%d", name[2]); note(what, name[3]);
    return 0;
}
static int fake_by_name(const char *name, void *old, size_t *size, void *new, size_t new_size) {
    if (old || size || !new) abort();
    note(name + 6, new_size == 16 ? ((uint64_t *)new)[0] * 1000000 + ((uint64_t *)new)[1] : *(uint32_t *)new);
    if (new_size != 16 && new_size != 4) abort();
    return 0;
}
int main(int argc, char **argv) {
    pthread_threadid_np(NULL, &me);
    char name[256]; proc_name(getpid(), name, sizeof name);
    with_kernel = argc > 1 && !strcmp(argv[1], "kernel");
    char *line[] = {"live", "profile", name, "0.1", "1000", "calls", "kernel", NULL};       // as typed
    if (!with_kernel) line[6] = NULL;
    const int bad = live_main(with_kernel ? 7 : 6, line);
    fprintf(stderr, "ORDER %s\n", order);
    return bad;
}
