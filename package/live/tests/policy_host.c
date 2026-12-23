// SPDX-License-Identifier: MIT
// The launchd policy of BootWatchdogPolicy.c (run.sh cuts it out) with stand-ins for the kernel's calls: which jobs does the file switch off?
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

typedef void *proc_t;
typedef int64_t user_ssize_t;
static char page[0x1000], file[8192];                  // launchd's scratch page and disabled.plist
static size_t length;
static const char *arguments;                          // "name=value name=value"

static size_t join(char *to, const char *more, size_t size) {
    size_t have = strlen(to), add = strlen(more);
    if (have + 1 < size) snprintf(to + have, size - have, "%s", more);
    return have + add;
}
static int argument(const char *name, void *to, int size) {
    size_t n = strlen(name);
    for (const char *at = arguments; *at; at += strcspn(at, " "), at += *at == ' ') {
        if (strncmp(at, name, n) || at[n] != '=') continue;
        const char *value = at + n + 1;
        if (size == sizeof(int)) *(int *)to = atoi(value);
        else snprintf(to, (size_t)size, "%.*s", (int)strcspn(value, " "), value);
        return 1;
    }
    return 0;
}
static int out(const void *from, uint64_t to, size_t n) { if (to + n > sizeof(page)) abort(); memcpy(page + to, from, n); return 0; }
static int in(uint64_t from, void *to, size_t n) { if (from + n > sizeof(page)) abort(); memcpy(to, page + from, n); return 0; }
struct mkdir_args { uint64_t path; int mode; };
struct open_args { uint64_t path; int flags, mode; };
struct write_args { int fd; uint64_t cbuf; size_t nbyte; };
struct fchown_args { int fd, uid, gid; };
struct fchmod_args { int fd, mode; };
struct fsync_args { int fd; };
struct close_args { int fd; };
struct unlink_args { uint64_t path; };
struct fstat64_args { int fd; uint64_t ub; };
struct k_stat { unsigned st_uid, st_gid, st_mode; off_t st_size; };
static int k_mkdir(proc_t p, struct mkdir_args *a, int *r) { (void)p; (void)a; (void)r; return EEXIST; }
static int k_open(proc_t p, struct open_args *a, int *r) {
    (void)p;
    if (strstr(page + a->path, "disabled.plist")) { if (!(a->flags & O_TRUNC)) abort(); length = 0; }
    *r = 3; return 0;
}
static int k_write(proc_t p, struct write_args *a, user_ssize_t *r) {
    (void)p; if (length + a->nbyte >= sizeof(file)) abort();
    memcpy(file + length, page + a->cbuf, a->nbyte); length += a->nbyte; file[length] = 0; *r = (user_ssize_t)a->nbyte; return 0;
}
static int k_done(proc_t p, void *a, int *r) { (void)p; (void)a; (void)r; return 0; }
static int k_stat(proc_t p, struct fstat64_args *a, int *r) {
    struct k_stat st = {0, 0, S_IFREG | 0644, (off_t)length};
    (void)p; (void)r; return out(&st, a->ub, sizeof(st));
}
static void uke_gunyah_wdt_start(void) {}
static void asteroids_exec_log_start(void) {}
static const char *asteroids_exec_substitute(const char *path) { return path; }
const char *(*native_gpu_addon_exec_substitute)(const char *);

#undef strlcat
#define strlcat join
#define PE_parse_boot_argn argument
#define copyout out
#define copyin in
#define mkdir k_mkdir
#define open k_open
#define write k_write
#define fchown k_done
#define fchmod k_done
#define fsync k_done
#define unlink k_done
#define sys_close k_done
#define sys_fstat64 k_stat
#define stat64 k_stat
#define printf(...) ((void)0)
#include "policy.inc"
#undef printf

static int off(const char *label) {                    // how often the file switches this job off
    char key[128]; int n = 0;
    snprintf(key, sizeof(key), "<key>%s</key><true/>", label);
    for (const char *at = file; (at = strstr(at, key)); ++at) ++n;
    return n;
}
static int keys(void) { int n = 0; for (const char *at = file; (at = strstr(at, "<key>")); ++at) ++n; return n; }
static void start(const char *with) {
    arguments = with; length = 0; file[0] = 0;
    int error = sheng_boot_watchdog_policy(NULL, 0);
    if (error) { fprintf(stderr, "policy \"%s\": error %d\n", with, error); exit(1); }
}
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "policy_host.c:%d: \"%s\": %s\n%s\n", __LINE__, arguments, #x, file); exit(1); } } while (0)

int main(void) {
    static const char *const loops[] = {"com.apple.fairplayd.A2", "com.apple.fairplayd.H2", "com.apple.filesystems.fskitd", "com.apple.aonsensed", "com.apple.lskdd",
        "com.apple.spotlightknowledged.updater"};
    start("lite=1");
    const int all = keys();
    const size_t whole = length;
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]); ++i) CHECK(off(loops[i]) == 1);
    CHECK(off("com.apple.watchdogd") == 1 && off("com.apple.iconservicesagent") == 0 && off("com.apple.CommCenter") == 0);
    CHECK(!strncmp(file, "<?xml", 5) && !strcmp(file + length - 16, "</dict></plist>\n"));
    int listed = 2;                                    // watchdogd and watchdog; then every label of the list, whole, valid and once
    for (const char *c = lite_jobs; *c; ++listed) {
        char label[128]; size_t n = strcspn(c, ",");
        CHECK(n < sizeof(label)); memcpy(label, c, n); label[n] = 0;
        CHECK(!strncmp(label, "com.apple.", 10) && !strstr(label + 1, "com.apple.") && off(label) == 1);
        CHECK(strspn(label, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") == n);
        c += n; if (*c) { ++c; CHECK(*c); }
    }
    CHECK(listed == all);
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]); ++i) {   // lite-keep brings back this one and no other
        char with[128]; snprintf(with, sizeof(with), "lite=1 lite-keep=%s", loops[i]);
        start(with); CHECK(off(loops[i]) == 0 && keys() == all - 1);
    }
    start("lite=1 lite-keep=com.apple.lskdd,com.apple.aonsensed"); CHECK(!off("com.apple.lskdd") && !off("com.apple.aonsensed") && keys() == all - 2);
    start("lite=1 lite-keep=com.apple.lskd"); CHECK(off("com.apple.lskdd") == 1 && keys() == all);
    start("lite=1"); CHECK(!off("com.apple.spotlightknowledged"));   // the search service itself stays
    start("lite=1 lite-keep=com.apple.lskddx"); CHECK(off("com.apple.lskdd") == 1 && keys() == all);
    start("lite=0"); CHECK(!off("com.apple.lskdd") && keys() == 2);
    start("lite=1 gpu-addon=1"); CHECK(!off("com.apple.bluetoothd") && off("com.apple.lskdd") == 1);
    start("lite=1 disable-jobs=com.apple.cameracaptured"); CHECK(off("com.apple.cameracaptured") == 1 && keys() == all + 1);
    start("lite=1 disable-jobs=com.apple.cameracaptured,com.apple.CommCenter"); CHECK(off("com.apple.CommCenter") == 1 && keys() == all + 2);
    printf("launchd policy: ok (%d jobs off, %zu of %zu bytes)\n", all, whole, sizeof(policy));
    return 0;
}
