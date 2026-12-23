// SPDX-License-Identifier: BSD-2-Clause-Patent
// LiveAccess.c's part of the start guard against a pretended kernel: when it asks, and what it starts. Nothing is started here.
// And its end by a signal: launchd has to see a failure, or it leaves the access off.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

static const int *states;              // the kernel's answers in turn, the last one again and again; -1: no such name
static int asked, ordered, launched;
static int standin_sysctl(const char *name, void *old, size_t *size, void *new, size_t length) {
    (void)new; (void)length;
    const int state = states[0];
    if (strcmp(name, "kern.start_guard")) _exit(3);
    ++asked;
    if (states[1] != -2) ++states;
    if (state == -1) { errno = ENOENT; return -1; }
    memcpy(old, &state, sizeof state); *size = sizeof state;
    return 0;
}
static int standin_spawn(pid_t *child, const char *path, char *const *arguments) {
    ++launched;
    ordered += !strcmp(path, "/usr/libexec/unixnu-live") && !strcmp(arguments[0], path) && !strcmp(arguments[1], "reboot-bootloader") && !arguments[2];
    if (!(*child = fork())) _exit(0);
    return 0;
}
static void quiet(int level, const char *format, ...) { (void)level; (void)format; }
#define sysctlbyname standin_sysctl
#define posix_spawn(child, path, actions, attributes, arguments, environment) ((void)(environment), standin_spawn(child, path, arguments))
#define syslog(...) quiet(__VA_ARGS__)
#define dispatch_after(when, queue, block) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC), queue, block)
#define main live_access_main
#define LIVE_PORT 1
#define PROGRAMS "/usr/libexec/"      // STATE comes from run.sh
#define LISTEN ""
#define INTERFACE 0
#include "../LiveAccess.c"
#undef main

static int ended(void) {
    int status = 0;
    char line[200] = "", want[200];
    const pid_t child = fork();
    if (!child) {
        catch_stop();
        for (;;) pause();
    }
    usleep(200000);
    kill(child, SIGTERM);
    waitpid(child, &status, 0);
    FILE *file = fopen(kHistory, "r");
    if (!file || !fgets(line, sizeof line, file)) return printf("live access, signal: FAILED: no history\n");
    fclose(file);
    snprintf(want, sizeof want, " [%d] signal 15 from %d live_access\n", child, getpid());
    if (!WIFEXITED(status) || !WEXITSTATUS(status) || !strstr(line, want)) return printf("live access, signal: FAILED: status %#x, %s", status, line);
    struct stat now;
    for (int i = 0; i < 3000; ++i) note("server ended, status", 1, -1);
    if (stat(kHistory, &now) || now.st_size < 32000 || now.st_size > 33000) return printf("live access, signal: FAILED: history of %lld bytes\n", (long long)now.st_size);
    puts("live access, signal: ok");
    return 0;
}

int main(void) {
    static const struct { const char *name; int states[8], asked, ordered; } cases[] = {
        {"a kernel without the guard", {-1, -2}, 1, 0}, {"no such argument", {0, -2}, 1, 0}, {"a login", {1, 1, 1, 2, -2}, 4, 0},
        {"no login", {1, 1, 1, 3, -2}, 4, 1}, {"this program starts after the time", {3, -2}, 1, 1}, {"and after the last pings", {4, -2}, 1, 1},
    };
    int failed = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
        states = cases[i].states; asked = ordered = launched = 0;
        guard(); usleep(300000);
        if (asked != cases[i].asked || ordered != cases[i].ordered || launched != ordered) { ++failed; printf("start guard, live access: FAILED: %s\n", cases[i].name); }
    }
    if (!failed) puts("start guard, live access: ok");
    return ended() || failed;
}
