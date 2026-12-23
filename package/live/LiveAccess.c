// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids (iOS 27), lab images only (scripts/build-live-access.py): keeps the SSH server of the live access running and announces it on
// the local network. At start it makes the server's host key on this phone (once) and the directory of command names the shell uses.
// live-access=0 on the kernel command line keeps it off.
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>
#include "../BootResetLab.h"
#include "live_commands.h"   // generated: {"name", "/usr/libexec/program"} rows

// The build Mac's test (build-live-access.py --host) sets its own paths, listens on 127.0.0.1 and announces to that Mac only.
#ifndef STATE
#define STATE "/private/var/db/unixnu/live"
#define PROGRAMS "/usr/libexec/"
#define LISTEN ""
#define INTERFACE 0
#endif
static const char kServer[] = PROGRAMS "unixnu-dropbear", kHostKey[] = STATE "/host_ed25519";
extern char **environ;
static volatile pid_t server;

static int run(char *const argv[]) {
    pid_t pid;
    int error = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ), status = 0;
    if (error) return error;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return status;
}

// Command names of the multi-call programs and of the shell; names the OS has itself stay the OS's (its directories come first in PATH).
static void link_commands(void) {
    char path[256], target[256];
    for (size_t i = 0; i < sizeof kCommands / sizeof *kCommands; ++i) {
        snprintf(path, sizeof path, STATE "/bin/%s", kCommands[i][0]);
        ssize_t n = readlink(path, target, sizeof target - 1);
        if (n > 0 && (target[n] = 0, !strcmp(target, kCommands[i][1]))) continue;
        unlink(path);
        if (symlink(kCommands[i][1], path)) syslog(LOG_ERR, "unixnu live: %s: %s", path, strerror(errno));
    }
}

static void announce(void);
static void again(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{ announce(); });
}
static void DNSSD_API registered(DNSServiceRef service, DNSServiceFlags flags, DNSServiceErrorType error, const char *name,
                                 const char *type, const char *domain, void *context) {
    (void)flags; (void)type; (void)domain; (void)context;
    if (!error) return syslog(LOG_NOTICE, "unixnu live: announced as %s", name);
    syslog(LOG_ERR, "unixnu live: announcement failed: %d", error);
    DNSServiceRefDeallocate(service);
    again();
}
static void announce(void) {
    DNSServiceRef service = NULL;
    DNSServiceErrorType error = DNSServiceRegister(&service, 0, INTERFACE, "rootstock-phone", "_rootstock-live._tcp", NULL, NULL,
                                                   htons(LIVE_PORT), 0, NULL, registered, NULL);
    if (!error) error = DNSServiceSetDispatchQueue(service, dispatch_get_global_queue(0, 0));
    if (!error) return;
    if (service) DNSServiceRefDeallocate(service);
    again();
}

// start-guard (BootResetLab.h): the kernel keeps the time and says when it is over; the restart is the one `live reboot-bootloader` makes.
static void guard(void) {
    int32_t state = 0;
    size_t size = sizeof state;
    if (sysctlbyname("kern.start_guard", &state, &size, NULL, 0) || size != sizeof state) return;
    if (state == START_GUARD_WAITING)
        return dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{ guard(); });
    if (state < START_GUARD_FIRED) return;
    char *order[] = {PROGRAMS "unixnu-live", "reboot-bootloader", NULL};
    syslog(LOG_NOTICE, "unixnu live: no login in time, restarting into the bootloader");
    syslog(LOG_NOTICE, "unixnu live: the restart's answer: %d", run(order));
}

static void stop(int signal) {
    if (server > 0) kill(server, SIGTERM);
    _exit(signal == SIGTERM ? 0 : 1);
}

int main(void) {
    char args[1024] = {0};
    size_t size = sizeof args - 1;
    if (getuid() != 0) return 77;
    if (!sysctlbyname("kern.bootargs", args, &size, NULL, 0) && strstr(args, "live-access=0")) return 0;
    umask(022);
    mkdir("/private/var/db/unixnu", 0755);
    mkdir(STATE, 0700);
    mkdir(STATE "/bin", 0755);
    chmod(STATE, 0700);
    link_commands();
    if (access(kHostKey, R_OK)) {
        char *make[] = {PROGRAMS "unixnu-dropbearkey", "-t", "ed25519", "-f", (char *)kHostKey, NULL};
        int status = run(make);
        syslog(LOG_NOTICE, "unixnu live: new host key, status %d", status);
    }
    signal(SIGTERM, stop);
    announce();
    dispatch_async(dispatch_get_global_queue(0, 0), ^{ guard(); });
    for (;;) {
        char port[32];
        snprintf(port, sizeof port, LISTEN "%d", LIVE_PORT);
        char *argv[] = {(char *)kServer, "-F", "-p", port, "-r", (char *)kHostKey, NULL};
        pid_t pid = 0;
        int status = 0, error = posix_spawn(&pid, kServer, NULL, NULL, argv, environ);
        if (!error) {
            server = pid;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            server = 0;
        }
        syslog(LOG_ERR, "unixnu live: server ended (start error %d, status %d), again in 3 s", error, status);
        sleep(3);
    }
}
