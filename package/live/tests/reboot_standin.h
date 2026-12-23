// SPDX-License-Identifier: BSD-2-Clause-Patent
// LiveTool.m's restart against a pretended kernel, launchd and reboot call; what would happen goes to stderr. Never restarts this machine.
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "BootResetLab.h"
#include "TouchLog.h"
static int standin_sysctl(const char *name, void *old, size_t *size, void *new, size_t length) {
    if (!strcmp(name, "kern.start_guard")) {                            // GUARD is its state; a kernel before it does not know the name
        if (!getenv("GUARD")) { errno = ENOENT; return -1; }
        int state = atoi(getenv("GUARD"));
        if (new && state >= START_GUARD_FIRED) { errno = EBUSY; return -1; }
        if (new && state) state = START_GUARD_ENDED;
        memcpy(old, &state, sizeof state); *size = sizeof state;
        return 0;
    }
    if (!strcmp(name, "kern.touch_log")) {                              // TOUCH_FRAMES: so many were recorded, two fingers and then one
        if (new) { fprintf(stderr, "stand-in: touch log %u s\n", *(uint32_t *)new); return 0; }
        if (!getenv("TOUCH_FRAMES")) { errno = ENXIO; return -1; }
        struct touch_log *log = old;
        uint32_t busy = 0;
        memset(log, 0, sizeof *log);
        *log = (struct touch_log){.version = TOUCH_LOG_VERSION, .size = sizeof *log, .now_ns = 1, .until_ns = 1ull << 62};
        for (int i = 0, n = atoi(getenv("TOUCH_FRAMES")); i < n; ++i) {
            struct touch_log_frame f = {.ns = 5000000000ull + i * 12000000ull, .flags = i % 2 ? 0 : TOUCH_LOG_LATCHED};
            const uint8_t two[84] = {0, 0x22, 0, 0xff, 0x81, 0xf4, 0x03, 0xe8, 0x1f, 0, 0, 0, 0x41, 0xf4, 0x15, 0x78, 0x80}, one[84] = {0, 0x21, 0, 0xff, 0x81, 0xf4, 0x03, 0xe8, 0x1f};
            touch_log_parse(&f, i + 1 < n ? two : one);
            touch_log_add(log, &busy, &f);
        }
        return 0;
    }
    if (strcmp(name, "kern.boot_reset")) return sysctlbyname(name, old, size, new, length);
    if (getenv("OLD_IMAGE")) { errno = ENOENT; return -1; }
    const int order = new && length == 4 ? *(int *)new : 0;
    if (order == BOOT_RESET_WATCHDOG_CHECK && getenv("NO_WATCHDOG_CHECK")) { errno = EINVAL; return -1; }     // a kernel that does not know the check yet
    struct boot_reset_answer a = {.refused = order == BOOT_RESET_WATCHDOG_CHECK ? (getenv("CORE_FILE_OPEN") ? 2 : getenv("WATCHDOG_STOPPED") != NULL) : getenv("CELL_REFUSED") ? 5 : 0};
    fprintf(stderr, "stand-in: order %d\n", order);
    strcpy(a.text, order == BOOT_RESET_WATCHDOG_CHECK ? (a.refused == 2 ? "core file open, a panic would NOT unmount the volumes; watchdog: armed and pinged" : a.refused ? "watchdog: not armed" : "watchdog: armed and pinged") : order == 0 ? "psci v10001 | spmi v70010000 sdam48=04 read=0 ok=1" : a.refused ? "mark refused: apid 9 is owned by EE 2" : "mark: cell 00 -> 04 rc=0");
    memcpy(old, &a, sizeof a); *size = sizeof a;
    return 0;
}
static int standin_spawn(pid_t *child, const char *path, char *const *arguments) {
    fprintf(stderr, "stand-in: %s %s %s\n", path, arguments[1], arguments[2]);
    if (!(*child = fork())) _exit(getenv("LAUNCHD_REFUSED") ? 1 : 0);
    return 0;
}
static int standin_reboot_np(int how, const char *message) { fprintf(stderr, "stand-in: reboot_np %#x %s\n", how, message); errno = EBUSY; return -1; }
static void *standin_dlsym(void *from, const char *name) {
    if (strcmp(name, "reboot_np")) return dlsym(from, name);
    return getenv("NO_REBOOT_NP") ? NULL : (void *)standin_reboot_np;       // never this machine's own
}
static void standin_sync(void) { fprintf(stderr, "stand-in: sync\n"); }
static unsigned standin_sleep(unsigned seconds) { fprintf(stderr, "stand-in: sleep %u\n", seconds); return 0; }
static int standin_reboot(int how) { fprintf(stderr, "stand-in: reboot %d\n", how); return 0; }
#define sysctlbyname standin_sysctl
#define posix_spawn(child, path, actions, attributes, arguments, environment) ((void)(environment), standin_spawn(child, path, arguments))
#define reboot standin_reboot
#define dlsym standin_dlsym
#define sync() standin_sync()
#define sleep(seconds) standin_sleep(seconds)
