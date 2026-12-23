// SPDX-License-Identifier: BSD-2-Clause-Patent
// The watchdog part of BootReset.c, the start guard of BenchProbe.c and the ping thread of BootWatchdogPolicy.c (run.sh cuts them out) against a model of the hypervisor's watchdog, with kernel threads and a clock that
// only moves when every thread sleeps. Each case runs in a process of its own, as each start of the phone does.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef int boolean_t, kern_return_t, wait_result_t;
typedef int thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0, MAXPRI_KERNEL = 95, BASEPRI_PREEMPT = 92, THREAD_UNINT = 0, NSEC_PER_MSEC = 1000000 };
#define THREAD_CONTINUE_NULL NULL
typedef void *event_t;

static uint64_t now = 85000000;                                         // microseconds; the phone arms it 85 s after its start
static struct { int on, bitten; uint64_t limit, last; } dog;
static void look(void) { if (dog.on && now - dog.last >= dog.limit) dog.bitten = 1; }
static int no_status, no_time, no_enable, no_disable, no_thread;          // what the hypervisor or the kernel refuses
static uint64_t smc2(uint64_t call, uint64_t a, uint64_t b, uint64_t more[2]) {
    look();
    if (more) { more[0] = a; more[1] = call == 0x86000006 ? (now - dog.last) / 1000 : b; }
    switch (call) {
    case 0x86000005: if (a == 3 ? no_enable : no_disable) return -1; dog.on = a == 3; dog.last = now; return 0;
    case 0x86000006: return no_status ? -1 : 0;
    case 0x86000007: dog.last = now; return 0;
    case 0x86000008: if (no_time) return -1;
                                                        // above 0x8000 the times are reserved: taken with 0 as on the phone, and nothing is known to follow
        dog.limit = a <= 0x8000 && b <= 0x8000 ? b * 1000 : UINT64_MAX; return 0;
    }
    abort();
}

// One thread runs at a time: turn is its number, -1 the test itself.
static struct { thread_continue_t body; uint64_t wake; int gone; pthread_t thread; } threads[8];
static int count, turn = -1;
static __thread int self;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change = PTHREAD_COND_INITIALIZER;
static void give(int to, int me) {
    turn = to; pthread_cond_broadcast(&change);
    while (turn != me) pthread_cond_wait(&change, &lock);
}
static void IOSleep(unsigned ms) { threads[self].wake = now + ms * 1000ull; give(-1, self); }
static unsigned wait_ms;
static void assert_wait_timeout(event_t event, int how, unsigned time, unsigned scale) { (void)event; (void)how; wait_ms = time * (scale / NSEC_PER_MSEC); }
static void thread_block(thread_continue_t none) { (void)none; IOSleep(wait_ms); }
static void *enter(void *number) {
    self = (int)(intptr_t)number;
    pthread_mutex_lock(&lock);
    while (turn != self) pthread_cond_wait(&change, &lock);
    threads[self].body(NULL, 0);
    threads[self].gone = 1; turn = -1; pthread_cond_broadcast(&change);
    pthread_mutex_unlock(&lock);
    return NULL;
}
static kern_return_t kernel_thread_start_priority(thread_continue_t body, void *arg, int priority, thread_t *made) {
    (void)arg; (void)priority;
    if (no_thread) return 5;
    threads[count].body = body; threads[count].wake = now; *made = count;
    pthread_create(&threads[count].thread, NULL, enter, (void *)(intptr_t)count);
    ++count;
    return KERN_SUCCESS;
}
static void thread_deallocate(thread_t t) { (void)t; }
static void pass(unsigned seconds) {
    const uint64_t end = now + seconds * 1000000ull;
    for (;;) {
        int next = -1;
        for (int i = 0; i < count; ++i) if (!threads[i].gone && threads[i].wake <= end && (next < 0 || threads[i].wake < threads[next].wake)) next = i;
        if (next < 0) break;
        if (now < threads[next].wake) now = threads[next].wake;
        look(); give(next, -1);
    }
    now = end; look();
}

static uint64_t mach_absolute_time(void) { return now; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000; }
static int core_file;
extern boolean_t kdp_has_polled_corefile(void);
boolean_t kdp_has_polled_corefile(void) { return core_file; }
unsigned panic_active(void);
unsigned panic_active(void) { return 0; }                               // as on the phone: the panic screen never sets it
#include "../../BootResetLab.h"
#include <stdarg.h>
static char logged[2000];
static int took_a_lock;                                                 // printed after a panic: the stopped core may hold the lock for that
extern char boot_progress_panic_text[2048];
static void IOLog(const char *format, ...) {
    took_a_lock |= boot_progress_panic_text[0] != 0;
    va_list list; va_start(list, format);
    vsnprintf(logged + strlen(logged), sizeof logged - strlen(logged), format, list); va_end(list);
}
int boot_reset_watchdog(uint32_t deadline, char *text, unsigned cap);
int boot_reset_watchdog_off(char *text, unsigned cap);
int boot_reset_watchdog_check(char *text, unsigned cap);
static char said[2000];
static void say(const char *format, ...) {
    took_a_lock |= boot_progress_panic_text[0] != 0;
    va_list list; va_start(list, format);
    vsnprintf(said + strlen(said), sizeof said - strlen(said), format, list); va_end(list);
}
static boolean_t interrupts = 1;
static boolean_t ml_set_interrupts_enabled(boolean_t on) { const boolean_t before = interrupts; interrupts = on; return before; }
#define STARTUP(when, rank, function)
enum { FALSE = 0 };
#ifndef __clang__
#define weak_import weak                                                // GCC's name for it: the address may be missing, so the check for it stays a check
#endif
// The log's writer (BootLog.c): a round reads the panic's text, writes, is counted, and is on flash a moment later.
extern volatile uint32_t boot_log_state __attribute__((weak_import)), boot_log_rounds __attribute__((weak_import)), boot_log_errors __attribute__((weak_import));
static unsigned log_half_ms = 100;                                      // before and after a round is counted
static int log_stops, log_fails, log_has_panic, log_busy;               // it waits for a stopped core; its writes fail; the panic is on flash; in a round
static void stand_still(void) { for (;;) { threads[self].wake = UINT64_MAX; give(-1, self); } }
static void log_writer(void *a, wait_result_t w) {
    (void)a; (void)w;
    for (boot_log_state = 2;; IOSleep(2000)) {
        if (log_stops) stand_still();
        const int has = boot_progress_panic_text[0] != 0;
        log_busy = 1; IOSleep(log_half_ms); ++boot_log_rounds; IOSleep(log_half_ms); log_busy = 0;
        if (log_fails) ++boot_log_errors; else log_has_panic |= has;
    }
}
static void log_starts(void) { thread_t t; if (kernel_thread_start_priority(log_writer, NULL, 0, &t)) abort(); }
// The ordinary restart (PSCI SYSTEM_RESET). Only a thread may ask, never the core that panicked, and nobody asks for more than one.
enum { GOES, REFUSED, HANGS, PANICS };
static int asks, answer; static uint64_t asked_at; static int asked_well;
static uint64_t psci(uint64_t call, uint64_t a) {
    if (call != 0x84000009u || a || self < 0) abort();
    look(); ++asks; asked_at = now; asked_well = dog.on && !dog.bitten && log_has_panic && !log_busy && !took_a_lock;
    if (answer == REFUSED) return -1;
    if (answer == GOES) { dog.on = 0; for (int i = 0; i < count; ++i) threads[i].wake = UINT64_MAX; }
    if (answer == PANICS && !boot_progress_panic_text[0]) strcpy(boot_progress_panic_text, "a second one");   // the panic screen keeps the first text
    stand_still(); abort();
}
enum { PsciSystemReset = 0x84000009u };
static uint32_t cell_marked;
static void sheng_smc_call(uint64_t r[8]) { r[0] = smc2(r[0], r[1], r[2], NULL); }
#include "pet.inc"
#define printf say
#include "watchdog.inc"
#undef printf
char boot_progress_panic_text[2048];
volatile uint32_t boot_log_state, boot_log_rounds, boot_log_errors;
static void panic_screen(void) { strcpy(boot_progress_panic_text, "userspace panic: panic-test"); }

// The start guard: its lines go to said, a login is the call the kernel's handler makes for the SSH server.
#include <errno.h>
#include <stdbool.h>
#define NSEC_PER_SEC 1000000000ull
static uint64_t bench_now_ns(void) { return now * 1000; }
static int argument = -1, panic_restart = 1;                            // start-guard=, -1 none; panic-restart=
static int PE_parse_boot_argn(const char *name, void *value, size_t size) {
    const int one = 1, *const given = !strcmp(name, "start-guard") ? &argument : !strcmp(name, "panic-restart") ? &panic_restart : !strcmp(name, "mark-bootloader") ? &one : NULL;
    if (!given || *given < 0) return 0;
    memcpy(value, given, size); return 1;
}
static int mark_fails;
static int boot_reset_mark_bootloader(char *text, unsigned cap) { snprintf(text, cap, "mark"); cell_marked = !mark_fails; return mark_fails; }
#define printf say
#ifndef __clang__                                                       // GCC does not know "#pragma unused"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include "guard.inc"
#ifndef __clang__
#pragma GCC diagnostic pop
#endif
#include "early.inc"
#undef printf

static char text[252];                                                  // as in boot_reset_answer
static void arm(uint32_t deadline) { if (boot_reset_watchdog(deadline, text, sizeof text)) abort(); }
static int asked(int answer, const char *part) { return boot_reset_watchdog_check(text, sizeof text) == answer && strstr(text, part) != NULL; }

static int not_armed(void) { return asked(1, "watchdog: not armed"); }
static int not_pinged_yet(void) { arm(UINT32_MAX); return asked(1, "NOT pinged"); }
static int ready(void) { arm(UINT32_MAX); pass(3600); return !dog.bitten && asked(0, "watchdog: armed and pinged") && !strstr(text, "core file") && strstr(text, "core=0") && strstr(text, "longest=5000 ") && !logged[0]; }
static int core_open(void) {
    arm(UINT32_MAX); pass(5); core_file = 1;
    return asked(2, "core file open, a panic would NOT unmount the volumes; watchdog: armed and pinged") && strstr(text, "core=1") && strlen(text) < sizeof text - 40;
}
static int core_open_and_not_armed(void) { core_file = 1; return asked(2, "core file open") && strstr(text, "not armed"); }
static int held(void) { arm(UINT32_MAX); pass(5); boot_reset_hold = 1; return asked(1, "NOT pinged"); }
static int restart_after_panic(void) {
    arm(UINT32_MAX); pass(125); panic_screen(); const int no = asked(1, "NOT pinged"); pass(24); const int early = dog.bitten; pass(7);
    return no && !early && dog.bitten;
}
static int restart_after_hold(void) { arm(UINT32_MAX); pass(125); boot_reset_hold = 1; pass(31); return dog.bitten; }
static int restart_after_deadline(void) { arm(100); pass(100); const int early = dog.bitten; pass(31); return !early && dog.bitten; }
// Every phone start has the second thread too: launchd's policy starts it about two seconds after the arming.
static void policy(void) { pass(2); const int before = count; uke_gunyah_wdt_start(); uke_gunyah_wdt_start(); if (count > before + 1) abort(); }
static int both_ready(void) { arm(UINT32_MAX); policy(); pass(3600); return !dog.bitten && asked(0, "armed and pinged"); }
static int both_panic(void) { arm(UINT32_MAX); policy(); pass(125); panic_screen(); pass(24); const int early = dog.bitten; pass(7); return !early && dog.bitten; }
static int both_hold(void) { arm(UINT32_MAX); policy(); pass(125); boot_reset_hold = 1; pass(31); return dog.bitten; }
static int both_deadline(void) { arm(100); policy(); pass(98); const int early = dog.bitten; pass(31); return !early && dog.bitten; }
static int policy_alone(void) { smc2(0x86000008, 30000, 30000, NULL); smc2(0x86000005, 3, 0, NULL); policy(); pass(3600); return !dog.bitten; }   // armed by the firmware
static int policy_before_arming(void) { policy(); pass(30); arm(UINT32_MAX); pass(125); const int early = dog.bitten; panic_screen(); pass(31); return !early && dog.bitten; }
// Nothing runs for a while, from just before a ping: the pings of 24 seconds are lost, then those of 26.
static int stall(unsigned seconds) { arm(UINT32_MAX); pass(124); now += 900000 + seconds * 1000000ull; look(); pass(3600); return dog.bitten; }
static int stalled(void) { return !stall(24) && strstr(logged, "28900 ms without a ping, the longest so far; at 30000") && !strstr(strchr(logged, '\n') + 1, "ms") && asked(0, "longest=28900 "); }
static int stalled_too_long(void) { return stall(26); }
static int said_when_armed(void) { arm(UINT32_MAX); return dog.limit == 30000000 && strstr(text, "armed 0") && strstr(text, "bite 30 s later") && strstr(text, "set 7530 7530") && strlen(text) < 159; }
static int let_go(void) { arm(UINT32_MAX); pass(30); const int rc = boot_reset_watchdog_off(text, sizeof text); pass(600); return !rc && !dog.bitten && asked(1, "not armed"); }

// The guard's thread starts with the watchdog's; both run beside the policy's, as on the phone.
static void guarded(int seconds) { argument = seconds; arm(UINT32_MAX); guard_arm(0); policy(); }
static int heard(const char *part) { return strstr(said, part) != NULL; }
static int guard_absent(void) { guarded(-1); pass(3600); return !dog.bitten && !said[0] && guard_state == START_GUARD_OFF && !guard_end("dropbear") && !said[0]; }
static int guard_wrong(int seconds, int refused) {
    argument = seconds; arm(UINT32_MAX); guard_arm(refused); pass(4000);
    return !dog.bitten && guard_state == START_GUARD_OFF && heard("NOT armed") == (seconds != 0) && !heard("FIRED");
}
static int guard_zero(void) { return guard_wrong(0, 0); }
static int guard_short(void) { return guard_wrong(59, 0); }
static int guard_long(void) { return guard_wrong(3601, 0); }
static int guard_no_cell(void) { return guard_wrong(300, 5) && heard("the restart cell is not marked"); }
static int guard_login(void) {
    guarded(300); pass(296);
    const int ok = !guard_end("dropbear") && guard_state == START_GUARD_ENDED && heard("ended by dropbear after 298 s");
    said[0] = 0; pass(7200);
    return ok && !guard_end("dropbear") && !said[0] && guard_state == START_GUARD_ENDED && !dog.bitten;      // later logins say nothing
}
static int guard_last_moment(void) {                                    // half a second before the thread would have fired
    guarded(300); pass(297); now += 500000; const int ok = !guard_end("dropbear");
    pass(3600); return ok && guard_state == START_GUARD_ENDED && !heard("FIRED") && !boot_reset_stop && !dog.bitten;
}
static int guard_no_login(void) {                                       // the ordered restart is due at 300 s and has its 30 s
    guarded(300); pass(297); const int before = guard_state == START_GUARD_WAITING && !heard("FIRED");
    pass(2); const int at = guard_state == START_GUARD_FIRED && heard("FIRED: no ssh login in 300 s"); pass(28);
    return before && at && guard_state == START_GUARD_FIRED && !boot_reset_stop && !dog.bitten;
}
static int guard_late_login(void) {
    guarded(300); pass(305); const int late = guard_end("dropbear");
    pass(60); return late == EBUSY && heard("dropbear came too late") && dog.bitten;
}
static int guard_order_hangs(void) {                                    // nothing restarts the phone: the hardware does, 55 to 62 s after the order
    guarded(300); pass(298); pass(54); const int early = dog.bitten; pass(9);
    return !early && dog.bitten && guard_state == START_GUARD_HELD && heard("no more watchdog pings");
}
static int guard_and_display(void) {                                    // after the guard has stopped the pings the display reads a register, with its own hold around it
    guarded(300); pass(298); pass(34); const int held = guard_state == START_GUARD_HELD; boot_reset_hold = 1; pass(1); boot_reset_hold = 0;
    pass(28); return held && dog.bitten;
}
static int guard_no_watchdog(void) {
    argument = 300; guard_arm(0); pass(1000);
    return !dog.bitten && guard_state == START_GUARD_HELD && heard("the watchdog is NOT armed");
}
static int guard_panic_first(void) { guarded(300); pass(100); panic_screen(); pass(31); return dog.bitten && !heard("FIRED"); }

// The loader's watchdog: armed by SEC, pinged once more when the loader ended four seconds before the kernel's first look.
static void loader(void) { dog.on = 1; dog.limit = 30000000; dog.last = now - 4000000; wdt_from_loader(); }
static int lived(unsigned seconds) { pass(seconds); return !dog.bitten; }
static int loader_none(void) { wdt_from_loader(); return !count && !said[0] && dog.last == 0; }
// The loader armed nothing, and the bootloader's own ping is young after a quick start: pings for nothing, no claim, and the same end.
static int loader_only_bootloader(int wanted) {
    panic_restart = wanted; dog.last = now - 20000000; wdt_from_loader(); const int ok = !dog.on && heard("last ping 20000 ms ago, perhaps") && !heard("runs");
    pass(1); boot_lab_early(); return ok && lived(3600) && threads[0].gone && (wanted == 1 ? asked(0, "armed and pinged") : not_armed() && !dog.on);
}
static int loader_young_ping(void) { return loader_only_bootloader(1); }
static int loader_young_ping_not_wanted(void) { return loader_only_bootloader(-1); }
static int loader_armed(void) {
    loader(); pass(1); boot_lab_early(); policy(); const int ok = lived(3600) && asked(0, "armed and pinged") && heard("last ping 4000 ms ago") && interrupts && threads[0].gone;
    panic_screen(); pass(24); const int early = dog.bitten; pass(7); return ok && !early && dog.bitten;
}
static int loader_slow(void) { loader(); const int ok = lived(84); boot_lab_early(); policy(); return ok && lived(3600); }       // on the phone it was armed after 33 s
static int loader_stops(void) { loader(); const int ok = lived(84); pass(7); return ok && dog.bitten; }                          // the kernel never gets to its arming
static int loader_panic(void) { loader(); pass(3); panic_screen(); pass(24); const int early = dog.bitten; pass(7); return !early && dog.bitten; }
static int loader_let_go(const char *why) { loader(); pass(1); boot_lab_early(); return lived(3600) && !dog.on && not_armed() && heard(why) && interrupts; }  // without the policy's pings
static int loader_not_wanted(void) { panic_restart = -1; return loader_let_go("watchdog: off 0"); }
static int loader_no_cell(void) { mark_fails = 5; return loader_let_go("the restart cell is not marked"); }
static int loader_no_time(void) { no_time = 1; return loader_let_go("set time -1, enable -1, not armed, off 0"); }
static int loader_no_enable(void) { no_enable = 1; return loader_let_go("set time 0, enable -1, not armed, off 0"); }
static int loader_no_status(void) { loader(); no_status = 1; pass(1); boot_lab_early(); return lived(3600) && !dog.on && heard("status -1, not armed"); }
static int loader_no_thread(void) { loader(); no_thread = 1; pass(1); boot_lab_early(); return lived(3600) && !dog.on && heard("no thread, not armed, off 0"); }
static int loader_no_early_thread(void) { no_thread = 1; loader(); no_thread = 0; pass(1); boot_lab_early(); return heard("NO thread") && lived(3600) && asked(0, "armed and pinged"); }
static int loader_stays_on(void) {                                      // it can be neither taken over nor switched off: pinged for good, but not over a panic
    no_time = no_disable = 1; loader(); pass(1); boot_lab_early(); const int ok = lived(3600) && dog.on && heard("off -1");
    panic_screen(); pass(31); return ok && dog.bitten;
}
static int refused_let_go(void) {                                       // `panic-restart off`, and the hypervisor refuses
    loader(); pass(1); boot_lab_early(); policy(); pass(100); no_disable = 1; const int rc = boot_reset_watchdog_off(text, sizeof text); return rc && lived(3600) && dog.on;
}

// panic-restart=2: the kernel asks for the restart itself.
static uint64_t panic_at, last_ping;
static void ask_start(int wanted) { panic_restart = wanted; log_starts(); boot_lab_early(); policy(); pass(123); }
static void ask_panic(void) { panic_screen(); panic_at = now; last_ping = dog.last; }
// Nothing was asked, or it did not help: the same end as without the argument, 25 to 30 s after the panic, and not one ping since.
static int bites(int asked_before) {
    pass(24); const int early = dog.bitten; pass(7);
    return !early && dog.bitten && dog.last == last_ping && asks == asked_before && (!asks || asked_well) && !took_a_lock && !strcmp(boot_progress_panic_text, "userspace panic: panic-test");
}
static int says(const char *part) { return strstr(boot_reset_ask_text, part) != NULL; }
static int ask_not_wanted(void) { ask_start(1); ask_panic(); return bites(0) && !boot_reset_ask_text[0]; }
static int ask_hour(void) { ask_start(2); pass(3600); return !asks && !dog.bitten && asked(0, "armed and pinged") && heard("armed 0") && !boot_reset_ask_text[0]; }
static int ask_goes(void) {
    ask_start(2); int ok = 1;
    ask_panic(); pass(4); ok &= !asks; pass(30);
    return ok && asks == 1 && asked_well && !dog.bitten && dog.last == last_ping && asked_at - panic_at < 13000000 && says("asks for a restart");
}
static int ask_moments_with(unsigned half_ms) {                         // wherever the panic falls between two pings and two rounds: 0.3 s apart, over a minute
    for (int tenths = 0; tenths < 200 * 3; tenths += 3) {
        int status = 0; const pid_t child = fork();
        if (!child) {
            log_half_ms = half_ms; ask_start(2); pass(tenths / 10); now += tenths % 10 * 100000; ask_panic(); pass(35);
            _exit(!(asks == 1 && (asked_well || (half_ms > 1000 && log_has_panic)) && !took_a_lock && !dog.bitten && dog.last == last_ping && asked_at - panic_at < 24000000));
        }
        waitpid(child, &status, 0); if (status) { printf("ask: %d.%d s\n", tenths / 10, tenths % 10); return 0; }
    }
    return 1;
}
static int ask_moments(void) { return ask_moments_with(100); }
static int ask_moments_slow(void) { return ask_moments_with(1400); }    // the panic is on flash all the same, even if the next round has begun
static int ask_refused(void) { ask_start(2); answer = REFUSED; ask_panic(); return bites(1) && says("refused (-1)"); }
static int ask_hangs(void) { ask_start(2); answer = HANGS; ask_panic(); return bites(1); }
static int ask_panics(void) { ask_start(2); answer = PANICS; ask_panic(); return bites(1); }
static int ask_twice(void) { ask_start(2); ask_panic(); pass(3); panic_screen(); pass(30); return asks == 1 && asked_well && !dog.bitten; }
// Threads of a start: 0 the log's, 1 the watchdog's. The second panic takes the core one of them runs on, or the first one held what it needs.
static int ask_two_threads(void) {                                      // off and on again within a ping: the old thread goes on beside the new one
    ask_start(2); boot_reset_watchdog_off(text, sizeof text); arm(UINT32_MAX); pass(100); answer = REFUSED; ask_panic(); return wdt_threads == 2 && bites(1);
}
static int ask_second_panic(int thread) { ask_start(2); ask_panic(); pass(6); threads[thread].wake = UINT64_MAX; return pass(18), !dog.bitten && (pass(7), dog.bitten) && !asks && dog.last == last_ping; }
static int ask_second_panic_writer(void) { return ask_second_panic(0) && says("did not get to flash"); }
static int ask_second_panic_asker(void) { return ask_second_panic(1); }
static int ask_core_with_the_timer(void) { ask_start(2); ask_panic(); threads[1].wake = UINT64_MAX; return bites(0); }
static int ask_lock_of_the_log(void) { ask_start(2); log_stops = 1; ask_panic(); return bites(0) && says("did not get to flash"); }
static int ask_log_fails(void) { ask_start(2); log_fails = 1; ask_panic(); return bites(0) && says("did not get to flash"); }
static int ask_log_ends(void) { ask_start(2); ask_panic(); pass(5); boot_log_state = 4; pass(26); return !asks && dog.bitten && dog.last == last_ping; }
static int ask_no_log(void) { panic_restart = 2; boot_lab_early(); policy(); pass(123); ask_panic(); return bites(0) && says("no log is written"); }
static int ask_too_early(void) { panic_restart = 2; log_starts(); pass(10); panic_screen(); pass(600); return !asks && !dog.on && !boot_reset_ask_text[0]; }
static int ask_too_early_loader(void) { panic_restart = 2; log_starts(); loader(); pass(3); ask_panic(); return bites(0); }
static int ask_no_cell(void) { mark_fails = 5; ask_start(2); panic_screen(); pass(600); return !asks && !dog.on && heard("the restart cell is not marked"); }
static int ask_cell_lost(void) { ask_start(2); mark_fails = 5; boot_reset_mark_bootloader(text, sizeof text); ask_panic(); return bites(0); }
static int ask_not_armed(void) { no_enable = 1; panic_restart = 2; log_starts(); boot_lab_early(); panic_screen(); pass(600); return !asks && !dog.on; }
static int ask_let_go(void) { ask_start(2); boot_reset_watchdog_off(text, sizeof text); panic_screen(); pass(600); return !asks && !dog.bitten; }
static int ask_only_panics(void) { ask_start(2); boot_reset_stop = 1; pass(31); return !asks && dog.bitten; }       // the start guard's way
static int ask_hold(void) { ask_start(2); boot_reset_hold = 1; pass(31); return !asks && dog.bitten; }              // a stuck register

int main(void) {
    static const struct { const char *name; int (*run)(void); } cases[] = {
        {"not armed: refused", not_armed}, {"no ping yet: refused", not_pinged_yet}, {"armed: pinged for an hour, and said so", ready},
        {"a core file is open: refused, with the reason", core_open}, {"a core file is open and nothing armed: refused", core_open_and_not_armed},
        {"held pings: refused", held}, {"a panic: restart 25 to 30 s later", restart_after_panic}, {"held pings: restart", restart_after_hold},
        {"after the deadline: restart", restart_after_deadline}, {"let go: no restart", let_go},
        {"24 s without a ping: no restart", stalled}, {"26 s without a ping: restart", stalled_too_long}, {"the time is one the hypervisor knows, and the log says it", said_when_armed},
        {"two threads, an hour: no restart", both_ready}, {"two threads, a panic: restart", both_panic}, {"two threads, held pings: restart", both_hold},
        {"two threads, after the deadline: restart", both_deadline}, {"the policy's thread alone keeps the firmware's watchdog quiet", policy_alone},
        {"the policy's thread first, then armed, a panic: restart", policy_before_arming},
        {"guard: no argument", guard_absent}, {"guard: 0", guard_zero}, {"guard: too short", guard_short}, {"guard: too long", guard_long},
        {"guard: the restart cell is not marked", guard_no_cell}, {"guard: a login in time ends it for good", guard_login},
        {"guard: a login in the last second", guard_last_moment},
        {"guard: no login, the ordered restart is due", guard_no_login}, {"guard: a login after that is too late", guard_late_login},
        {"guard: the ordered restart hangs", guard_order_hangs}, {"guard: the display reads a register afterwards", guard_and_display}, {"guard: the same without a watchdog", guard_no_watchdog},
        {"guard: a panic before its time", guard_panic_first},
        {"no loader's watchdog: nothing is done", loader_none}, {"loader: taken over, an hour, then a panic", loader_armed},
        {"no loader's watchdog, but a young ping", loader_young_ping}, {"the same without panic-restart=1", loader_young_ping_not_wanted},
        {"loader: a slow start of 84 s", loader_slow}, {"loader: the kernel stops before its arming", loader_stops}, {"loader: a panic before the arming", loader_panic},
        {"loader: no panic-restart=1", loader_not_wanted}, {"loader: the restart cell is not marked", loader_no_cell},
        {"loader: the time is refused", loader_no_time}, {"loader: the enabling is refused", loader_no_enable},
        {"loader: the status is refused", loader_no_status}, {"loader: no thread", loader_no_thread}, {"loader: no thread for the first pings", loader_no_early_thread},
        {"loader: it cannot be switched off", loader_stays_on}, {"let go, and the hypervisor refuses", refused_let_go},
        {"ask: panic-restart=1 never does", ask_not_wanted}, {"ask: an hour without a panic", ask_hour}, {"ask: after the log, before the bite, armed", ask_goes},
        {"ask: a panic at 200 different moments", ask_moments}, {"ask: the same with a slow flash", ask_moments_slow}, {"ask: refused", ask_refused}, {"ask: the call hangs", ask_hangs}, {"ask: a panic inside the call", ask_panics},
        {"ask: a second panic elsewhere", ask_twice}, {"ask: two threads, one request", ask_two_threads}, {"ask: a second panic stops the log", ask_second_panic_writer}, {"ask: a second panic stops the asking thread", ask_second_panic_asker},
        {"ask: the stopped core has the thread's timer", ask_core_with_the_timer}, {"ask: the stopped core has the log's lock", ask_lock_of_the_log},
        {"ask: the log's writes fail", ask_log_fails}, {"ask: the log ends", ask_log_ends}, {"ask: no log", ask_no_log},
        {"ask: a panic before the cell is marked", ask_too_early}, {"ask: the same after an armed loader", ask_too_early_loader},
        {"ask: the cell is not marked", ask_no_cell}, {"ask: the cell was marked, a later try failed", ask_cell_lost}, {"ask: the watchdog is not armed", ask_not_armed},
        {"ask: let go before the panic", ask_let_go}, {"ask: not for the start guard", ask_only_panics}, {"ask: not for a hang", ask_hold},
    };
    int failed = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        int status = 0;
        fflush(stdout);
        const pid_t child = fork();
        if (!child) { pthread_mutex_lock(&lock); self = -1; _exit(cases[i].run() ? 0 : 1); }
        waitpid(child, &status, 0);
        if (status) { ++failed; printf("watchdog: FAILED: %s\n", cases[i].name); }
    }
    if (!failed) puts("watchdog: ok");
    return failed != 0;
}
