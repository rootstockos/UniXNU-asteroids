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
static int standin_sysctl(const char *name, void *old, size_t *size, void *new, size_t length) {
    if (!strcmp(name, "kern.start_guard")) {                            // GUARD is its state; a kernel before it does not know the name
        if (!getenv("GUARD")) { errno = ENOENT; return -1; }
        int state = atoi(getenv("GUARD"));
        if (new && state >= START_GUARD_FIRED) { errno = EBUSY; return -1; }
        if (new && state) state = START_GUARD_ENDED;
        memcpy(old, &state, sizeof state); *size = sizeof state;
        return 0;
    }
    if (strcmp(name, "kern.boot_reset")) return sysctlbyname(name, old, size, new, length);
    if (getenv("OLD_IMAGE")) { errno = ENOENT; return -1; }
    const int order = new && length == 4 ? *(int *)new : 0;
    if (order == BOOT_RESET_WATCHDOG_CHECK && getenv("NO_WATCHDOG_CHECK")) { errno = EINVAL; return -1; }     // the kernel of an image up to SCAN9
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
