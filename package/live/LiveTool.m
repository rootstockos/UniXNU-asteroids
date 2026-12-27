// SPDX-License-Identifier: BSD-2-Clause-Patent
// unixnu-live: what the live access shell cannot get from iOS's own programs (lab images only).
//   dmesg [-f]              the kernel message buffer; -f follows it
//   top [SECONDS] [ROWS]    CPU use per process over SECONDS (default 2) and of every CPU
//   shot FILE.png           the main display, drawn once more by the render server
//   oslog [PROCESS]         the unified log, live, of one process or of all
//   stop NAME               SIGTERM to every process of that name (launchd starts its own jobs again)
//   pid NAME                process ids of that name
//   stacks PROCESS SECONDS [MS]   where every thread of the process is, looked at every MS (default 2) milliseconds, as addresses with times in
//                           microseconds since the start of the phone, the clock of `bench`; stacks-names.py puts names to them. With it the
//                           CPU time of every thread that ran, user and kernel (by kind of core where the kernel counts that), the
//                           process's page faults and how long its threads were runnable. `stacks PROCESS SECONDS MS main` looks at the main
//                           thread alone and runs before everything else: a look at all threads takes 1.4 to 2.9 ms on the phone, and while the
//                           big cores were full the recorder got no turn for up to 60 ms
//   profile PROCESS SECONDS [US] [calls] [kernel]   the kernel's own sampler on one process: user stacks every US (default 1000) microseconds,
//                           who ran on which core; with `calls` its system calls, page faults and interrupts, with `kernel` the kernel stacks too (Profile.h, profile-names.py)
//   cpu [PROCESS]           what loads, atomics, calls, page faults and thread switches cost here, in ns and cycles (CpuTest.h)
//   maps PROCESS [TEXT]     the files the process has mapped (inode, path); REPLACED: its path leads to another file by now. Only paths with TEXT
//   brightness [LEVEL]      the brightness iOS holds, what it may control, and the last level it asked the panel for; LEVEL 0.02..1 sets it as
//                           the slider does, `raw` 10..4095 goes to the panel's service past iOS
//   may-write PID FILE      whether the process's sandbox lets it create FILE (exit status 0 yes, 1 no)
//   touch-log [on SECONDS | off]   the touch panel's last 2048 frames as they came (TouchLog.h): time, whether the panel had said that there is a new
//                           one, and every finger's number, event and position. Off until asked for, ends after SECONDS (at most 600), `off`
//                           empties it. Positions on the keyboard are what was typed: only with somebody who knows that it is on
//   sysctl NAME [VALUE]     a kernel value, text or number (iOS has no sysctl program); VALUE sets one of kSettable
//   busy                    whether IOKit still counts itself busy, and with which services; reads only
//   wired                   who holds the kernel's wired memory, largest first; reads only. iOS answers this twice in 24 h, then refuses
//   reboot-bootloader       restart into the bootloader: marks the power chip's restart cell, reads it back, then an ordinary iOS restart;
//                           without a checked cell it does not restart
//   boot-cell               what that cell holds now and whether it can be written; changes nothing
//   panic-restart on|off    whether the hypervisor restarts a kernel that has stopped for 30 s (a panic otherwise stays on the screen)
//   start-guard [off]       with start-guard=SECONDS: whether the phone still restarts by itself for want of a login; off ends that
//   panic-test now          CRASHES THE PHONE on purpose, to see that restart: every program is ended and the volumes are unmounted first. Only with
//                           somebody at the phone; refused unless no core file is open, the watchdog is pinged and the restart cell was written and read back
//   activation              the activation state iOS holds, in its own word; only asks, changes nothing
//   lab-driver [approve]   the state of the signed driver switch (package/lab-driver) to stdout; approve takes a signed record from stdin
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include "../BootResetLab.h"
#include "../TouchLog.h"

// libproc.h is not in the iOS SDK.
int proc_listallpids(void *buffer, int size);
int proc_name(int pid, void *buffer, uint32_t size);
int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int size);
int proc_kmsgbuf(void *buffer, uint32_t size);
int sandbox_check(pid_t pid, const char *operation, int filter, ...);   // 0 allowed; filter 1: a path follows
#define MAX_PIDS 4096

// Where the text that is new in now[0..n) starts, given the last read before[0..have): behind the last place its end is found again; -1 if
// that is gone, because the buffer has turned over since. Neither text has the newline and the zero the kernel puts behind every copy.
static int new_text(const char *before, int have, const char *now, int n) {
    if (!have) return 0;
    int tail = have < 4096 ? have : 4096;
    for (int at = n - tail; at >= 0; --at)
        if (!memcmp(now + at, before + have - tail, tail)) return at + tail;
    return -1;
}
static int dmesg(bool follow) {
    static char now[4 << 20], before[4 << 20];
    int have = 0;
    do {
        int n = proc_kmsgbuf(now, sizeof now);
        if (n <= 0) { perror("proc_kmsgbuf"); return 1; }
        while (n && !now[n - 1]) --n;
        if (n && now[n - 1] == '\n') --n;   // the text's own newline, or one that ends a copy taken in the middle of a line
        int from = new_text(before, have, now, n);
        if (from < 0) { printf("\n[log -f: lines were lost here, the kernel's buffer turned over]\n"); from = 0; }
        fwrite(now + from, 1, n - from, stdout);
        if (!follow) putchar('\n');
        fflush(stdout);
        memcpy(before, now, n);
        have = n;
        if (follow) usleep(200000);
    } while (follow && !ferror(stdout));
    return 0;
}

struct sample { int pid; uint64_t cpu, memory; };
static int sample(struct sample *out) {
    static int pids[MAX_PIDS];
    int n = proc_listallpids(pids, sizeof pids), count = 0;
    for (int i = 0; i < n && i < MAX_PIDS; ++i) {
        struct rusage_info_v2 u = {0};
        if (proc_pid_rusage(pids[i], RUSAGE_INFO_V2, (rusage_info_t *)&u)) continue;
        out[count++] = (struct sample){pids[i], u.ri_user_time + u.ri_system_time, u.ri_phys_footprint};
    }
    return count;
}
static natural_t cpu_ticks(processor_cpu_load_info_t *load) {
    natural_t cpus = 0; mach_msg_type_number_t words = 0;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &cpus, (processor_info_array_t *)load, &words)) return 0;
    return cpus;
}
static int top(double seconds, int rows) {
    static struct sample a[MAX_PIDS], b[MAX_PIDS];
    mach_timebase_info_data_t base; mach_timebase_info(&base);
    processor_cpu_load_info_t l0, l1;
    natural_t cpus = cpu_ticks(&l0);
    int n = sample(a); uint64_t t0 = mach_absolute_time();
    usleep((useconds_t)(seconds * 1e6));
    int m = sample(b); uint64_t t1 = mach_absolute_time();
    cpus = MIN(cpus, cpu_ticks(&l1));
    printf("CPU busy:");
    for (natural_t c = 0; c < cpus; ++c) {
        unsigned d[CPU_STATE_MAX], all = 0;
        for (int s = 0; s < CPU_STATE_MAX; ++s) all += d[s] = l1[c].cpu_ticks[s] - l0[c].cpu_ticks[s];
        printf(" %u%%", all ? 100 - 100 * d[CPU_STATE_IDLE] / all : 0);
    }
    printf("\n%6s %7s %9s  %s\n", "PID", "CPU%", "MEM MB", "NAME");
    NSMutableArray *list = [NSMutableArray array];
    for (int i = 0; i < m; ++i) {
        uint64_t old = 0;
        for (int k = 0; k < n; ++k) if (a[k].pid == b[i].pid) { old = a[k].cpu; break; }
        [list addObject:@[@(100.0 * (b[i].cpu - MIN(old, b[i].cpu)) / (t1 - t0)), @(b[i].pid), @(b[i].memory)]];
    }
    [list sortUsingComparator:^(NSArray *x, NSArray *y) { return [y[0] compare:x[0]]; }];
    for (NSArray *row in [list subarrayWithRange:NSMakeRange(0, MIN((NSUInteger)rows, list.count))]) {
        char name[256] = "?"; proc_name([row[1] intValue], name, sizeof name);
        printf("%6d %7.1f %9.1f  %s\n", [row[1] intValue], [row[0] doubleValue], [row[2] unsignedLongLongValue] / 1048576.0, name);
    }
    return 0;
}

static int each(const char *name, int signal_number) {
    static int pids[MAX_PIDS]; int n = proc_listallpids(pids, sizeof pids), found = 0;
    for (int i = 0; i < n && i < MAX_PIDS; ++i) {
        char have[256] = {0};
        if (proc_name(pids[i], have, sizeof have) <= 0 || strcmp(have, name)) continue;
        ++found; printf("%d\n", pids[i]);
        if (signal_number && kill(pids[i], signal_number)) perror("kill");
    }
    if (!found) fprintf(stderr, "no process %s\n", name);
    return found ? 0 : 1;
}

// mach/mach_vm.h is not in the iOS SDK.
kern_return_t mach_vm_read_overwrite(vm_map_read_t task, mach_vm_address_t from, mach_vm_size_t size, mach_vm_address_t to, mach_vm_size_t *got);
kern_return_t task_read_for_pid(mach_port_name_t me, int pid, mach_port_name_t *task);
const void *_dyld_get_shared_cache_range(size_t *length);
#define FRAMES 120
#define STACKS 32768
#define THREADS 256
struct stack { uint32_t count; uint64_t frame[FRAMES]; };
struct seen { uint64_t id, from, to, cpu[4]; int stack, state; bool now; };
static uint64_t micros(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000; }
static uint64_t in_us(uint64_t mach) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return mach * base.numer / base.denom / 1000;
}
static bool copy_from(task_read_t task, uint64_t from, void *to, size_t size) {
    mach_vm_size_t got = 0;
    return !mach_vm_read_overwrite(task, from, size, (mach_vm_address_t)to, &got) && got == size;
}
#define ADDRESS(x) ((x) & 0x7fffffffffffull)       // without the signature arm64e keeps in the upper bits
// Where return addresses can point: the shared cache and the code of the images outside it.
static struct { uint64_t from, to; } code[1024];
static int codes;
static bool is_code(uint64_t a) {
    for (int i = 0; i < codes; ++i) if (a >= code[i].from && a < code[i].to) return !(a & 3);
    return false;
}
static void add_code(uint64_t from, uint64_t size) {
    if (size && codes < (int)(sizeof code / sizeof *code)) code[codes].from = from, code[codes++].to = from + size;
}
// The words of a stack from its stack pointer on, copied page by page as far as needed.
struct words { task_read_t task; uint64_t sp; size_t have; uint64_t at[8192]; };
static bool more_words(struct words *w) {
    const size_t size = MIN(sizeof w->at - w->have, 16384 - ((w->sp + w->have) & 16383));
    if (!size || !copy_from(w->task, w->sp + w->have, (char *)w->at + w->have, size)) return false;
    w->have += size;
    return true;
}
static bool record(struct words *w, uint64_t fp, uint64_t link[2]) {
    if (!fp || (fp & 7) || fp < w->sp) return false;
    while (fp + 16 > w->sp + w->have && fp + 16 <= w->sp + sizeof w->at && more_words(w)) {}
    if (fp + 16 <= w->sp + w->have) memcpy(link, (char *)w->at + (fp - w->sp), 16);
    else if (!copy_from(w->task, fp, link, 16)) return false;
    link[0] = ADDRESS(link[0]); link[1] = ADDRESS(link[1]);
    return true;
}
// A frame record that leads on over `links` more, or over at least one to the end of the chain.
static bool leads_on(struct words *w, uint64_t fp, int links) {
    for (uint64_t link[2], first = fp;; fp = link[0]) {
        if (!record(w, fp, link) || !is_code(link[1])) return false;
        if (!link[0]) return fp != first;
        if (!links--) return true;
        if (link[0] <= fp || link[0] - fp > 1 << 20) return false;
    }
}
// The thread runs on while its stack is read (a read port cannot hold it), so the innermost records are often overwritten by then. The
// callers further out are still there: where the chain breaks, go on at the next record above that leads on.
static void take_stack(task_read_t task, thread_read_t thread, struct stack *out) {
    static struct words w;
    uint64_t r[34] = {0}, link[2];                // x0..x28, fp, lr, sp, pc; one frame record
    mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
    out->count = 0;
    if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)r, &words)) return;
    w.task = task; w.sp = ADDRESS(r[31]) & ~7ull; w.have = 0;
    const size_t near = w.sp ? MIN((size_t)4096, 16384 - (w.sp & 16383)) : 0;
    if (near && copy_from(task, w.sp, w.at, near)) w.have = near;
    out->frame[out->count++] = ADDRESS(r[32]);
    out->frame[out->count++] = ADDRESS(r[30]);
    for (uint64_t fp = ADDRESS(r[29]), from = w.sp; out->count < FRAMES; from = fp + 16, fp = link[0]) {
        if (!leads_on(&w, fp, 2)) {
            uint64_t up = from;
            while (up + 16 <= w.sp + w.have || more_words(&w)) {
                if (leads_on(&w, up, 3)) break;
                up += 8;
            }
            if (up + 16 <= w.sp + w.have) fp = up;               // else fp is the outermost record, or nothing above is left
        }
        if (!record(&w, fp, link) || !is_code(link[1])) return;
        out->frame[out->count++] = link[1];
        if (!link[0]) return;
    }
}
static int same_stack(struct stack *all, int *slots, int *count, const struct stack *one) {
    uint64_t h = one->count;
    for (uint32_t i = 0; i < one->count; ++i) h = (h ^ one->frame[i]) * 0x100000001b3ull, h ^= h >> 29;
    for (uint32_t at = h % (STACKS * 2);; at = (at + 1) % (STACKS * 2)) {
        const int k = slots[at] - 1;
        if (k >= 0) {
            if (all[k].count == one->count && !memcmp(all[k].frame, one->frame, one->count * 8)) return k;
            continue;
        }
        if (*count == STACKS) return -1;
        all[*count] = *one; slots[at] = *count + 1;
        return (*count)++;
    }
}
// CPU time of a thread since it began, in us. thread_get_state has just taken the thread off its core, which is when the kernel adds up its
// time. Returns how many values: 4, user and kernel on the big cores, then on the little ones (the layout is xnu's struct proc_threadcounts,
// proc_info_private.h), or 2, user and kernel on any core: UniXNU's kernel has no CONFIG_PERVASIVE_CPI (no-apple-cpu-counters.patch) and
// answers ENOTSUP to the first.
#define PIDTHREADCOUNTS 34
static bool plain_times;
static int cpu_time(int pid, uint64_t id, thread_read_t thread, uint64_t out[4]) {
    struct { uint16_t kinds, pad; uint32_t more; struct { uint64_t instructions, cycles, user, system, energy; } at[2]; } x = {0};
    if (!plain_times && proc_pidinfo(pid, PIDTHREADCOUNTS, id, &x, sizeof x) >= 48 && x.kinds) {
        for (int k = 0; k < 2; ++k) out[2 * k] = in_us(x.at[k].user), out[2 * k + 1] = in_us(x.at[k].system);
        return 4;
    }
    if (errno == ENOTSUP) plain_times = true;
    struct thread_basic_info t; mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&t, &words)) return 0;
    out[0] = t.user_time.seconds * 1000000ull + t.user_time.microseconds; out[1] = t.system_time.seconds * 1000000ull + t.system_time.microseconds;
    out[2] = out[3] = 0;
    return 2;
}
static void print_images(task_read_t task, uint64_t cache, size_t cache_size) {
    struct task_dyld_info info; mach_msg_type_number_t words = TASK_DYLD_INFO_COUNT;
    struct dyld_all_image_infos all;
    if (task_info(task, TASK_DYLD_INFO, (task_info_t)&info, &words) || !copy_from(task, info.all_image_info_addr, &all, 32)) return;
    for (uint32_t i = 0; i < all.infoArrayCount && i < 4096; ++i) {
        struct dyld_image_info image; char path[1024] = {0};
        if (!copy_from(task, ADDRESS((uint64_t)all.infoArray) + i * sizeof image, &image, sizeof image)) break;
        const uint64_t base = ADDRESS((uint64_t)image.imageLoadAddress), name = ADDRESS((uint64_t)image.imageFilePath);
        if (base >= cache && base < cache + cache_size) continue;
        for (size_t n = 0; n < sizeof path - 1 && copy_from(task, name + n, path + n, 1) && path[n]; ++n) {}
        printf("image %llx %s\n", base, path);
        struct { struct mach_header_64 head; char commands[4096]; } m;
        if (!copy_from(task, base, &m, sizeof m)) continue;
        for (uint32_t c = 0, at = 0; c < m.head.ncmds && at + sizeof(struct segment_command_64) <= sizeof m.commands; ++c) {
            const struct segment_command_64 *g = (const void *)(m.commands + at);
            if (g->cmd == LC_SEGMENT_64 && !strcmp(g->segname, "__TEXT")) { add_code(base, g->vmsize); break; }
            if (!g->cmdsize) break;
            at += g->cmdsize;
        }
    }
}
// Real time, for one short look in every EVERY_MS. The kernel takes it back from a thread that computes far beyond that.
static bool run_first(double every_ms) {
    mach_timebase_info_data_t base; mach_timebase_info(&base);
    const double ms = 1e6 * base.denom / base.numer;
    struct thread_time_constraint_policy p = {.period = (uint32_t)(every_ms * ms), .computation = (uint32_t)(MIN(0.5, every_ms / 2) * ms), .constraint = (uint32_t)(every_ms * ms), .preemptible = 1};
    return !thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
static int stacks(const char *name, double seconds, double every_ms, bool only_main) {
    static int pids[MAX_PIDS]; int n = proc_listallpids(pids, sizeof pids), pid = 0;
    for (int i = 0; i < n && i < MAX_PIDS && !pid; ++i) {
        char have[256] = {0};
        if (proc_name(pids[i], have, sizeof have) > 0 && !strcmp(have, name)) pid = pids[i];
    }
    if (!pid) { fprintf(stderr, "no process %s\n", name); return 1; }
    task_read_t task;
    const kern_return_t refused = pid == getpid() ? (task = mach_task_self(), 0) : task_read_for_pid(mach_task_self(), pid, &task);
    if (refused) { fprintf(stderr, "the kernel does not let us read %s (%d): %s\n", name, pid, mach_error_string(refused)); return 1; }
    size_t cache_size = 0; const uint64_t cache = (uint64_t)_dyld_get_shared_cache_range(&cache_size);
    printf("stacks 1 %s %d\ncache %llx %zx\n", name, pid, cache, cache_size);
    add_code(cache, cache_size);
    print_images(task, cache, cache_size);
    struct stack *all = calloc(STACKS, sizeof *all), one;
    int *slots = calloc(STACKS * 2, sizeof *slots), count = 0, rounds = 0, full = 0;
    static struct seen seen[THREADS]; int threads = 0;
    mach_timebase_info_data_t base; mach_timebase_info(&base);
    const uint64_t end = micros() + (uint64_t)(seconds * 1e6), step = (uint64_t)(every_ms * 1e6 * base.denom / base.numer);
    uint64_t due = mach_absolute_time(), last = 0, longest = 0, busy = 0;
    struct task_events_info before = {0}; uint64_t ran = 0;
    if (only_main && !run_first(every_ms)) fprintf(stderr, "no real-time priority: expect gaps\n");
    while (micros() < end) {
        const uint64_t round = micros();
        if (last && round - last > longest) longest = round - last;
        last = round; ++rounds;
        thread_act_array_t list; mach_msg_type_number_t listed = 0;
        if (task_threads(task, &list, &listed)) { fprintf(stderr, "%s has ended\n", name); break; }
        for (int k = 0; k < threads; ++k) seen[k].now = false;
        for (mach_msg_type_number_t i = 0; i < listed; ++i) {   // the main thread is the first of the list
            if (only_main && i) { mach_port_deallocate(mach_task_self(), list[i]); continue; }
            thread_identifier_info_data_t who; mach_msg_type_number_t words = THREAD_IDENTIFIER_INFO_COUNT;
            struct thread_basic_info how; mach_msg_type_number_t more = THREAD_BASIC_INFO_COUNT;
            if (!thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&who, &words) && !thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t)&how, &more)) {
                take_stack(task, list[i], &one);
                const int stack = same_stack(all, slots, &count, &one);
                full += stack < 0;
                int k = 0;
                while (k < threads && seen[k].id != who.thread_id) ++k;
                if (k == threads && threads < THREADS) {
                    struct thread_extended_info x = {0}; mach_msg_type_number_t size = THREAD_EXTENDED_INFO_COUNT;
                    thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&x, &size);
                    printf("thread %llu %d %s\n", who.thread_id, x.pth_curpri, x.pth_name[0] ? x.pth_name : "-");
                    seen[threads++] = (struct seen){.id = who.thread_id, .stack = -2};
                }
                if (k < THREADS) {
                    struct seen *t = &seen[k];
                    uint64_t cpu[4]; int kinds;
                    if ((how.run_state == TH_STATE_RUNNING || t->stack != stack || t->state != how.run_state) && (kinds = cpu_time(pid, t->id, list[i], cpu)) && memcmp(cpu, t->cpu, sizeof cpu)) {
                        printf("cpu %llu %llu", t->id, micros());
                        for (int c = 0; c < kinds; ++c) printf(" %llu", cpu[c]);
                        putchar('\n');
                        memcpy(t->cpu, cpu, sizeof cpu);
                    }
                    if (t->stack != stack || t->state != how.run_state) {
                        if (t->stack != -2) printf("at %llu %d %llu %llu %d\n", t->id, t->state, t->from, t->to, t->stack);
                        t->from = round; t->stack = stack; t->state = how.run_state;
                    }
                    t->to = round; t->now = true;
                }
            }
            mach_port_deallocate(mach_task_self(), list[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)list, listed * sizeof *list);
        for (int k = 0; k < threads; ++k) {       // a thread that has ended frees its place
            if (seen[k].now) continue;
            if (seen[k].stack != -2) printf("at %llu %d %llu %llu %d\n", seen[k].id, seen[k].state, seen[k].from, seen[k].to, seen[k].stack);
            seen[k--] = seen[--threads];
        }
        struct task_events_info events; mach_msg_type_number_t words = TASK_EVENTS_INFO_COUNT;
        if (!task_info(task, TASK_EVENTS_INFO, (task_info_t)&events, &words) && memcmp(&events, &before, sizeof events)) {
            printf("task %llu %d %d %d %d %d %d\n", micros(), events.faults, events.pageins, events.cow_faults, events.syscalls_mach, events.syscalls_unix, events.csw);
            before = events;
        }
        // Runnable is on a core or waiting for one, over all threads of the process: what exceeds the CPU time was spent waiting for a core.
        struct rusage_info_v4 use;
        if (!proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&use) && use.ri_runnable_time != ran) {
            printf("run %llu %llu %llu\n", micros(), in_us(use.ri_runnable_time), in_us(use.ri_user_time + use.ri_system_time));
            ran = use.ri_runnable_time;
        }
        busy += micros() - round;
        due = MAX(due + step, mach_absolute_time());
        mach_wait_until(due);
    }
    for (int k = 0; k < threads; ++k) printf("at %llu %d %llu %llu %d\n", seen[k].id, seen[k].state, seen[k].from, seen[k].to, seen[k].stack);
    for (int k = 0; k < count; ++k) {
        printf("stack %d", k);
        for (uint32_t i = 0; i < all[k].count; ++i) printf(" %llx", all[k].frame[i]);
        putchar('\n');
    }
    printf("end %d %llu %llu %d\n", rounds, longest, rounds ? busy / rounds : 0, full);
    fprintf(stderr, "%d rounds, %d different stacks, %llu us per round, longest gap %llu us%s\n", rounds, count, rounds ? busy / rounds : 0, longest,
            full ? "; the table was full" : "");
    return ferror(stdout) || !rounds;
}

#include "Profile.h"
#include "CpuTest.h"

// The kernel values this tool sets, and between which bounds; all are 32-bit integers. A short list on purpose: a mistyped name or value
// of another one can stop the running system.
static const struct { const char *name; int least, most, step; } kSettable[] = {
    {"kern.preheat_min_bytes", 16384, 524288, 16384},   // the least a page fault reads from a file
    {"kern.maxvnodes", 20000, 200000, 1},
    {"kern.ubwc_scanout", 0, 0xfffff1, 1},               // the display fetches compressed frames: 0 or 1 (GopFramebuffer NativeScanUbwc.h)
    {"kern.picture_time", 0, 8000, 1},                   // iOS starts a frame this many us after a picture; 0 off (NativePictureTime.h)
    {"kern.panel_early", 0, 1, 1},                       // the panel's sleep out at iOS's power request, before the brightness (PanelSwitch.h)
    {"kern.gpu_rest", 0, 1, 1},                          // the GPU clock rests between the small jobs of a still screen (GpuDcvs.h)
    {"kern.ddr_perf", 0, 1, 1},                          // the DDR's performance mode while the CPUs vote high (MemVotes.h)
    {"kern.memlimit_small_factor", 1, 4, 1},             // times this for programs' limits up to 32 MB, for programs started from then on; 1 off
    {"kern.ubwc_scan_check", 1, 1, 1},                  // shows the frame on the screen both ways and signs it; read it for the result
};
static int set_kernel_value(const char *name, const char *text) {
    char *end;
    long value = strtol(text, &end, 0);
    for (size_t i = 0; i < sizeof kSettable / sizeof *kSettable; ++i) {
        if (strcmp(name, kSettable[i].name)) continue;
        if (end == text || *end || value < kSettable[i].least || value > kSettable[i].most || value % kSettable[i].step) {
            fprintf(stderr, "%s takes %d to %d in steps of %d\n", name, kSettable[i].least, kSettable[i].most, kSettable[i].step);
            return 64;
        }
        int number = (int)value;
        if (sysctlbyname(name, NULL, NULL, &number, sizeof number)) { perror(name); return 1; }
        return 0;
    }
    fprintf(stderr, "%s is not one of the values this tool sets\n", name);
    return 64;
}
static int kernel_value(const char *name) {
    union { char text[4096]; int number; long long large; } value = {{0}};
    size_t size = sizeof value - 1;
    if (sysctlbyname(name, &value, &size, NULL, 0)) { perror(name); return 1; }
    if (size == sizeof(int)) printf("%d\n", value.number);
    else if (size == sizeof(long long)) printf("%lld\n", value.large);
    else printf("%s\n", value.text);
    return 0;
}

@interface CADisplay : NSObject
+ (CADisplay *)mainDisplay;
@property(readonly) CGRect bounds;
@property(readonly) NSString *name;
@end

static int shot(const char *path) {
    void *core = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
    void (*render)(mach_port_t, CFStringRef, IOSurfaceRef, int, int) = core ? dlsym(core, "CARenderServerRenderDisplay") : NULL;
    CADisplay *display = [NSClassFromString(@"CADisplay") mainDisplay];
    if (!render || !display) { fprintf(stderr, "no render server call (%d) or no main display (%d)\n", !!render, !!display); return 1; }
    size_t width = display.bounds.size.width, height = display.bounds.size.height, row = (width * 4 + 255) & ~255ul;
    fprintf(stderr, "display %s, %zu x %zu\n", display.name.UTF8String, width, height);
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfaceAllocSize: @(row * height),
        (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')});
    if (!surface) { fprintf(stderr, "no surface\n"); return 1; }
    render(MACH_PORT_NULL, (__bridge CFStringRef)display.name, surface, 0, 0);
    // The call must return with the picture finished. Nobody draws into this surface afterwards, so a change in the next 0.2 s means that the
    // driver did not wait for the GPU; the later picture is the one kept.
    const uint32_t *pixels = NULL;
    size_t set = 0;
    uint64_t sums[2] = {0, 0};
    for (int look = 0; look < 2; ++look) {
        if (look) { IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL); usleep(200000); }
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        pixels = IOSurfaceGetBaseAddress(surface);
        set = 0;
        for (size_t i = 0; i < row / 4 * height; ++i) { set += pixels[i] != 0; sums[look] = (sums[look] ^ pixels[i]) * 0x100000001b3; }
    }
    if (sums[0] != sums[1]) fprintf(stderr, "warning: the picture was still being drawn when the call returned; this is it 0.2 s later\n");
    if (!set) fprintf(stderr, "warning: the render server wrote nothing (entitlement refused, or the screen is off)\n");
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef data = CGDataProviderCreateWithData(NULL, pixels, row * height, NULL);
    CGImageRef image = CGImageCreate(width, height, 8, 32, row, space, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, data, NULL, false,
                                     kCGRenderingIntentDefault);
    CGImageDestinationRef file = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@(path)], CFSTR("public.png"), 1, NULL);
    if (!image || !file) { fprintf(stderr, "cannot write %s\n", path); return 1; }
    CGImageDestinationAddImage(file, image, NULL);
    bool ok = CGImageDestinationFinalize(file);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (!ok) fprintf(stderr, "cannot write %s\n", path);
    return ok && set && sums[0] == sums[1] ? 0 : 1;
}

// LoggingSupport's live stream, the one the log tool uses.
@interface NSObject (LoggingSupport)
+ (id)liveLocalStore;
- (void)prepareWithCompletionHandler:(void (^)(id source, NSError *error))handler;
- (id)initWithLiveSource:(id)source;
- (void)setEventHandler:(void (^)(id event))handler;
- (void)setInvalidationHandler:(void (^)(id stream, NSUInteger code, id info))handler;
- (void)setFilterPredicate:(NSPredicate *)predicate;
- (void)setFlags:(NSUInteger)flags;
- (void)activate;
@end
static int oslog(const char *process) {
    if (!dlopen("/System/Library/PrivateFrameworks/LoggingSupport.framework/LoggingSupport", RTLD_NOW)) { fprintf(stderr, "%s\n", dlerror()); return 1; }
    static id stream;
    NSDateFormatter *clock = [NSDateFormatter new];
    clock.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    clock.dateFormat = @"HH:mm:ss.SSS";
    [[NSClassFromString(@"OSLogEventLiveStore") liveLocalStore] prepareWithCompletionHandler:^(id source, NSError *error) {
        if (!source) { fprintf(stderr, "no live log: %s\n", error.description.UTF8String); exit(1); }
        stream = [[NSClassFromString(@"OSLogEventLiveStream") alloc] initWithLiveSource:source];
        if (!stream) { fprintf(stderr, "no live log stream\n"); exit(1); }
        if (process) [stream setFilterPredicate:[NSPredicate predicateWithFormat:@"process == %@", @(process)]];
        [stream setEventHandler:^(id event) { @autoreleasepool {
            NSString *text = [event valueForKey:@"composedMessage"];
            if (!text.length) return;
            printf("%s %s[%d] %s: %s\n", [clock stringFromDate:[event valueForKey:@"date"]].UTF8String,
                   [[event valueForKey:@"process"] description].UTF8String, [[event valueForKey:@"processIdentifier"] intValue],
                   [[event valueForKey:@"subsystem"] ?: @"" description].UTF8String, text.UTF8String);
            fflush(stdout);
            if (ferror(stdout)) exit(0);
        }}];
        [stream setInvalidationHandler:^(id s, NSUInteger code, id info) { (void)s; (void)info; fprintf(stderr, "live log ended: %lu\n", (unsigned long)code); exit(1); }];
        [stream activate];
    }];
    dispatch_main();
}

// sandbox_check says no to every path that does not exist, so the file is there for the moment of the question.
static int may_write(pid_t pid, const char *path) {
    int made = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (made < 0 && errno != EEXIST) { perror(path); return 2; }
    int refused = sandbox_check(pid, "file-write-create", 1, path);
    if (made >= 0) { close(made); unlink(path); }
    return refused ? 1 : 0;
}

// XNU's struct proc_regionwithpathinfo (bsd/sys/proc_info.h), as far as it is used; flavor 22 answers with the first mapped file at or after
// an address (proc_info_private.h, PROC_PIDREGIONPATHINFO2).
struct mapped_file {
    uint32_t region[20]; uint64_t address, size;
    uint32_t device; uint16_t mode, links; uint64_t inode; uint8_t rest[136];
    char path[1024];
};
_Static_assert(sizeof(struct mapped_file) == 1272 && offsetof(struct mapped_file, path) == 248, "struct proc_regionwithpathinfo");
static int maps(const char *process, const char *text) {
    int pids[MAX_PIDS], count = proc_listallpids(pids, sizeof pids), found = 0, failed = 0;
    for (int i = 0; i < count; ++i) {
        char name[64] = "";
        if (proc_name(pids[i], name, sizeof name) <= 0 || strcmp(name, process)) continue;
        ++found;
        printf("%s %d\n", process, pids[i]);
        NSMutableSet *said = [NSMutableSet set];
        struct mapped_file file;
        int regions = 0;
        for (uint64_t at = 0; proc_pidinfo(pids[i], 22, at, &file, sizeof file) == sizeof file && file.address + file.size > at; at = file.address + file.size) {
            ++regions;
            NSString *line = [NSString stringWithFormat:@"%llu %s", file.inode, file.path];
            if (!file.path[0] || (text && !strstr(file.path, text)) || [said containsObject:line]) continue;
            [said addObject:line];
            struct stat now;
            const bool gone = !file.links || stat(file.path, &now) || now.st_ino != file.inode;
            printf("  %12llu %s%s\n", file.inode, file.path, gone ? "  REPLACED" : "");
        }
        if (!regions) { fprintf(stderr, "%d: no mapped file seen: %s\n", pids[i], strerror(errno)); failed = 1; }
    }
    if (!found) { fprintf(stderr, "no process %s\n", process); return 1; }
    return failed;
}

// Where a brightness gets stuck: backboardd's level (what the slider shows), or the panel's service (package/AsteroidsBacklight.cpp).
typedef uint32_t io_thing;
static struct {
    CFMutableDictionaryRef (*matching)(const char *); io_thing (*service)(mach_port_t, CFDictionaryRef); int (*conforms)(io_thing, const char *);
    CFTypeRef (*property)(io_thing, CFStringRef, CFAllocatorRef, uint32_t); int (*set)(io_thing, CFStringRef, CFTypeRef); int (*release)(io_thing);
} kit;
static struct { float (*level)(void); bool (*control)(void), (*automatic)(void); CFTypeRef (*begin)(CFAllocatorRef); void (*set)(float, int); } board;
static io_thing panel_service(void) {
    CFMutableDictionaryRef match = kit.matching("IOService");
    CFDictionarySetValue(match, CFSTR("IOPropertyMatch"), (__bridge CFDictionaryRef)@{@"backlight-control": @YES});
    return kit.service(MACH_PORT_NULL, match);   // takes over match
}
static int say_brightness(io_thing panel) {
    if (board.level) printf("iOS holds %.3f, control %s, automatic brightness %s\n", board.level(), board.control() ? "available" : "NOT available", board.automatic() ? "available" : "not available");
    else printf("iOS: no BackBoardServices\n");
    if (!panel) { printf("panel service: NOT FOUND\n"); return 1; }
    NSDictionary *said = CFBridgingRelease(kit.property(panel, CFSTR("IODisplayParameters"), NULL, 0));
    NSDictionary *level = [said isKindOfClass:[NSDictionary class]] ? said[@"brightness"] : nil;
    printf("panel service: %s, last asked for %s of %s..%s\n", kit.conforms(panel, "AppleARMBacklight") ? "found" : "found, NOT an AppleARMBacklight",
           [level[@"value"] description].UTF8String ?: "nothing", [level[@"min"] description].UTF8String ?: "?", [level[@"max"] description].UTF8String ?: "?");
    return 0;
}
// For a panel that stays black although it should be on: off (display off, sleep in) and on again, whatever its service believes. A level
// alone does not switch on a panel that the service already takes for on.
static int panel_restart(io_thing panel) {
    if (!panel) { fprintf(stderr, "panel service: NOT FOUND\n"); return 1; }
    NSDictionary *said = CFBridgingRelease(kit.property(panel, CFSTR("IODisplayParameters"), NULL, 0));
    NSDictionary *level = [said isKindOfClass:[NSDictionary class]] ? said[@"brightness"] : nil;
    const int before = [level[@"value"] intValue], after = before >= 10 ? before : 700;
    const int off = kit.set(panel, CFSTR("brightness"), (__bridge CFTypeRef)@0);
    usleep(1000000);   // the panel's own sequence takes 0.22 s
    const int on = kit.set(panel, CFSTR("brightness"), (__bridge CFTypeRef)@(after));
    printf("panel off: 0x%x, on with level %d: 0x%x\n", off, after, on);
    return off || on;
}
static int brightness(const char *way, const char *number) {
    const bool restart = way && !number && !strcmp(way, "panel-restart");
    if (restart) way = NULL;
    const bool raw = way && !strcmp(way, "raw");
    const char *text = raw ? number : way;
    char *end = NULL;
    const double value = text ? strtod(text, &end) : 0;
    if ((raw && !number) || (!raw && number) || (text && (end == text || *end || !(raw ? value >= 10 && value <= 4095 : value >= 0.02 && value <= 1)))) {   // raw 0 would turn the panel off
        fprintf(stderr, "brightness: 0.02..1, raw 10..4095, or panel-restart\n"); return 64;
    }
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    void *bks = dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices", RTLD_NOW);
    if (!io || !(kit.matching = dlsym(io, "IOServiceMatching")) || !(kit.service = dlsym(io, "IOServiceGetMatchingService")) || !(kit.conforms = dlsym(io, "IOObjectConformsTo")) ||
        !(kit.property = dlsym(io, "IORegistryEntryCreateCFProperty")) || !(kit.set = dlsym(io, "IORegistryEntrySetCFProperty")) || !(kit.release = dlsym(io, "IOObjectRelease"))) {
        fprintf(stderr, "brightness: no IOKit\n"); return 1;
    }
    if (bks && (board.control = dlsym(bks, "BKSDisplayBrightnessIsBrightnessLevelControlAvailable")) && (board.automatic = dlsym(bks, "BKSDisplayBrightnessIsAutoBrightnessAvailable")) &&
        (board.begin = dlsym(bks, "BKSDisplayBrightnessTransactionCreate")) && (board.set = dlsym(bks, "BKSDisplayBrightnessSet")))
        board.level = dlsym(bks, "BKSDisplayBrightnessGetCurrent");
    const io_thing panel = panel_service();
    if (restart) return panel_restart(panel);
    int failed = say_brightness(panel);
    if (text) {
        if (raw) {
            const int rc = panel ? kit.set(panel, CFSTR("brightness"), (__bridge CFTypeRef)@((int)value)) : -1;
            printf("set raw %d: 0x%x\n", (int)value, rc);
            failed |= rc != 0;
        } else if (board.level) {
            CFTypeRef transaction = board.begin(NULL);
            board.set((float)value, 1);
            if (transaction) CFRelease(transaction);
            printf("set %.3f as the slider does\n", value);
        } else failed = 1;
        usleep(1000000);   // the fade
        failed |= say_brightness(panel);
    }
    if (panel) kit.release(panel);
    return failed;
}

// The kernel's lab driver switch (package/lab-driver): its state goes to stdout as it is, an approval comes from stdin as it is.
static int lab_driver(bool approve) {
    uint8_t bytes[1024]; size_t size = sizeof bytes;
    if (!approve) {
        if (sysctlbyname("kern.lab_driver", bytes, &size, NULL, 0)) { perror("kern.lab_driver"); return errno == ENOENT ? 2 : 1; }
        return fwrite(bytes, 1, size, stdout) == size ? 0 : 1;
    }
    size = fread(bytes, 1, sizeof bytes, stdin);
    if (!sysctlbyname("kern.lab_driver", NULL, NULL, bytes, size)) return 0;
    fprintf(stderr, "the kernel refuses this driver: %s\n", errno == EAUTH ? "not signed with this image's lab key" : errno == ESTALE ? "signed for another boot" :
        errno == ENOSPC ? "too many drivers since the last restart; restart the phone" : errno == ENOTSUP ? "switched off (lab-driver=0)" : strerror(errno));
    return 1;
}

// mobileactivationd answers with the word it has stored ("Unactivated" if there is none); the question writes nothing.
static int activation(void) {
    NSString *(*state)(NSError **) = NULL;
    if (dlopen("/System/Library/PrivateFrameworks/MobileActivation.framework/MobileActivation", RTLD_NOW))
        state = (typeof(state))dlsym(RTLD_DEFAULT, "MAEGetActivationStateWithError");
    if (!state) { fprintf(stderr, "no such call: %s\n", dlerror()); return 2; }
    NSError *error = nil;
    NSString *word = state(&error);
    if (![word isKindOfClass:NSString.class]) { fprintf(stderr, "no answer: %s\n", error.description.UTF8String ?: "no reason given"); return 1; }
    printf("activation state: %s\n", word.UTF8String);
    return 0;
}

// kern.boot_reset: 0 = done and checked (order) or writable (order 0, which only reads).
static int boot_reset(int32_t order) {
    struct boot_reset_answer a = {0};
    size_t size = sizeof a;
    if (sysctlbyname("kern.boot_reset", &a, &size, order ? &order : NULL, order ? sizeof order : 0) || size != sizeof a) {
        perror("kern.boot_reset");
        return errno == ENOENT ? 2 : 1;
    }
    a.text[sizeof a.text - 1] = 0;
    const char *cell = strstr(a.text, "sdam48=");
    if (!order && cell) {
        const unsigned value = (unsigned)strtoul(cell + 7, NULL, 16);
        printf("restart cell: 0x%02x (%s), %s\n", value, value >> 1 == 2 ? "bootloader" : value >> 1 == 1 ? "recovery" : value >> 1 ? "other" : "normal start",
               a.refused ? "NOT writable" : "writable");
    }
    printf("%s\n", a.text);
    fflush(stdout);
    return a.refused ? 1 : 0;
}
// kern.start_guard: the state, after ending the guard if asked to.
static int start_guard(bool off) {
    static const char *const states[] = {"off", "waiting for the first ssh login", "ended", "FIRED: the phone restarts into the bootloader", "FIRED: the watchdog gets no more pings"};
    int32_t state = 0, end = 0;
    size_t size = sizeof state;
    if (sysctlbyname("kern.start_guard", &state, &size, off ? &end : NULL, off ? sizeof end : 0)) {
        if (errno == EBUSY) fprintf(stderr, "too late: the start guard has fired\n"); else perror("kern.start_guard");
        return errno == ENOENT ? 2 : 1;
    }
    printf("start guard: %s\n", state >= 0 && state < (int32_t)(sizeof states / sizeof *states) ? states[state] : "?");
    return 0;
}
static int reboot_bootloader(void) {
    const int refused = boot_reset(BOOT_RESET_MARK);
    if (refused) {
        fprintf(stderr, "NOT restarting: the restart cell is not checked, and a plain restart would start the other system\n");
        return refused;
    }
    sync();
    // launchd ends every program, then the kernel syncs and unmounts the volumes and resets.
    char *arguments[] = {"launchctl", "reboot", "system", NULL}, *environment[] = {NULL};
    pid_t child;
    int status = -1, error = posix_spawn(&child, "/usr/libexec/unixnu-launchctl", NULL, NULL, arguments, environment);
    if (!error && waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status)) {
        printf("restarting into the bootloader\n");
        return 0;
    }
    // The same without launchd: the kernel ends every program itself, then syncs and unmounts as above.
    fprintf(stderr, "launchd did not take the restart (%d, status 0x%x); asking the kernel\n", error, status);
    if (!reboot(RB_AUTOBOOT)) return 0;
    perror("reboot");
    fprintf(stderr, "NOT restarting; the cell stays marked, so the next restart ends in the bootloader\n");
    return 1;
}

// The kernel's own order (bsd/kern/kern_shutdown.c, reboot_kernel): end every program, write everything out, unmount the volumes, then panic. The
// flag for "at once" (RB_QUICK) would leave out all but the last step, so the value is this one bit. The headers show the names (RB_PANIC, RB_QUICK) to private code only.
enum { kPanicAfterUnmount = 0x800 };
static int panic_test(const char *word) {
    int (*order)(int, const char *) = (int (*)(int, const char *))dlsym(RTLD_DEFAULT, "reboot_np");
    if (!word || strcmp(word, "now")) {
        fprintf(stderr, "NOTHING DONE. `panic-test now` crashes the phone on purpose, to see that it restarts by itself. Only with somebody at the phone.\n");
        return 64;
    }
    if (!order) { fprintf(stderr, "NOTHING DONE: this system has no reboot_np, the call that unmounts the volumes before the panic\n"); return 1; }
    if (boot_reset(BOOT_RESET_WATCHDOG_CHECK)) {
        fprintf(stderr, "NOTHING DONE: a crash now would leave the volumes mounted or the phone crashed, or this kernel cannot tell. Its answer is above\n");
        return 1;
    }
    if (boot_reset(BOOT_RESET_MARK)) {
        fprintf(stderr, "NOTHING DONE: the restart cell is not checked, so the restart would start the other system\n");
        return 1;
    }
    printf("\nCRASHING THE PHONE ON PURPOSE in 5 seconds.\n"
           "  1. Every program ends, the volumes are written out and unmounted. The picture stops or goes black: seconds, at worst nearly 4 minutes.\n"
           "  2. The kernel panics. Perhaps white text: userspace panic: panic-test\n"
           "  3. Within about 75 seconds after that the phone restarts into the bootloader: `fastboot devices` prints a line.\n"
           "FIRST TEST: hold volume down from the moment the picture stops until the bootloader is there. SECOND TEST: touch nothing.\n"
           "NOTHING AFTER 6 MINUTES: hold power and volume down until the bootloader is there. The test has failed then.\n"
           "This connection ends now.\n");
    fflush(stdout);
    sleep(5);
    sync();
    order(kPanicAfterUnmount, "panic-test");
    perror("reboot_np");        // it does not come back when it works
    fprintf(stderr, "NOT crashed: the kernel did not take the order\n");
    return 1;
}

// MobileGestaltHelper writes its cache only while the registry is quiet; a service is named when it is busy and nothing below it is.
static int busy(void) {
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    kern_return_t (*whole)(mach_port_t, uint32_t *) = io ? dlsym(io, "IOKitGetBusyState") : NULL, (*one)(mach_port_t, uint32_t *) = io ? dlsym(io, "IOServiceGetBusyState") : NULL;
    kern_return_t (*all)(mach_port_t, const char *, uint32_t, mach_port_t *) = io ? dlsym(io, "IORegistryCreateIterator") : NULL;
    kern_return_t (*below)(mach_port_t, const char *, mach_port_t *) = io ? dlsym(io, "IORegistryEntryGetChildIterator") : NULL, (*name)(mach_port_t, char *) = io ? dlsym(io, "IORegistryEntryGetName") : NULL;
    mach_port_t (*next)(mach_port_t) = io ? dlsym(io, "IOIteratorNext") : NULL; kern_return_t (*release)(mach_port_t) = io ? dlsym(io, "IOObjectRelease") : NULL;
    if (!whole || !one || !all || !below || !name || !next || !release) { fprintf(stderr, "busy: no IOKit\n"); return 1; }
    uint32_t count = 0, own = 0; mach_port_t every = 0, entry, child, children;
    if (whole(0, &count) || all(0, "IOService", 1, &every)) { fprintf(stderr, "busy: IOKit does not answer\n"); return 1; }
    printf("IOKit: %s (%u)\n", count ? "busy" : "quiet", count);
    while ((entry = next(every))) {
        char text[128] = ""; bool leaf = true;
        if (!one(entry, &own) && own) {
            if (!below(entry, "IOService", &children)) {
                while ((child = next(children))) { uint32_t its = 0; if (!one(child, &its) && its) leaf = false; release(child); }
                release(children);
            }
            if (leaf && !name(entry, text)) printf("  %s (%u)\n", text, own);
        }
        release(entry);
    }
    release(every);
    return 0;
}

// XNU's mach_memory_info_t (osfmk/mach_debug/zone_info.h, not in the iOS SDK) and the flags of a row (osfmk/mach/vm_statistics.h).
struct wired_row { uint64_t flags, site, size, unused, largest, collectable, mapped, peak; uint16_t tag, zone, pad[2]; uint64_t more[3]; char name[80]; };
enum { kSiteTag = 0, kSiteKext = 1, kSiteCounter = 3, kSiteWired = 0x100, kSiteNamed = 0x400, kSiteZones = 12, kCountWired = 2, kCountBoot = 10 };
static int wired(void) {
    kern_return_t (*ask)(mach_port_t, void **, mach_msg_type_number_t *, void **, mach_msg_type_number_t *, struct wired_row **, mach_msg_type_number_t *) =
        dlsym(RTLD_DEFAULT, "mach_memory_info");
    void *names = NULL, *zones = NULL; struct wired_row *rows = NULL; mach_msg_type_number_t name_count = 0, zone_count = 0, count = 0;
    kern_return_t kr = ask ? ask(mach_host_self(), &names, &name_count, &zones, &zone_count, &rows, &count) : KERN_NOT_SUPPORTED;
    if (kr || !rows) { fprintf(stderr, "wired: the kernel does not answer (%d); it does so twice in 24 h\n", kr); return 1; }
    uint64_t total = 0, boot = 0, sum = 0, rest = 0;
    qsort_b(rows, count, sizeof *rows, ^(const void *a, const void *b) {
        uint64_t x = ((const struct wired_row *)a)->size, y = ((const struct wired_row *)b)->size;
        return x < y ? 1 : x > y ? -1 : 0;
    });
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        const struct wired_row *r = rows + i; unsigned kind = r->flags & 0xff;
        if (kind == kSiteCounter) { if (r->site == kCountWired) total = r->size; if (r->site == kCountBoot) boot = r->size; continue; }
        if (!(r->flags & kSiteWired) && (kind != kSiteTag || r->site != kSiteZones)) continue;   // the zones' row has no wired flag
        sum += r->size;
        if (r->size < 1 << 20) { rest += r->size; continue; }
        printf("%8.1f MiB  ", r->size / 1048576.0);
        if (r->flags & kSiteNamed) printf("%.80s\n", r->name);
        else printf("%s %llu\n", kind == kSiteKext ? "kext" : kind == kSiteTag ? "tag" : "kernel address", r->site);
    }
    printf("%8.1f MiB  rows below 1 MiB\n%8.1f MiB  taken before the memory manager started (kernel image, page list)\n%8.1f MiB  sum\n%8.1f MiB  wired, by the kernel's own count\n",
           rest / 1048576.0, boot / 1048576.0, (sum + boot) / 1048576.0, total / 1048576.0);
    return 0;
}

static int touch_log(const char *word, const char *time) {
    if (word) {
        char *end = NULL;
        const long asked = time ? strtol(time, &end, 10) : 0;
        const bool on = !strcmp(word, "on");
        if (on ? !time || end == time || *end || asked < 1 || asked > (long)TOUCH_LOG_MAX_S : time || strcmp(word, "off")) {
            fprintf(stderr, "touch-log [on 1..%u | off]\n", TOUCH_LOG_MAX_S);
            return 64;
        }
        uint32_t seconds = (uint32_t)asked;
        if (sysctlbyname("kern.touch_log", NULL, NULL, &seconds, sizeof seconds)) { perror("kern.touch_log"); return 1; }
        if (on) fprintf(stderr, "touch log: on for %u s. It shows what is typed on the keyboard; `touch-log off` ends and empties it\n", seconds);
        else fprintf(stderr, "touch log: off and empty\n");
        return 0;
    }
    static struct touch_log log;
    size_t size = sizeof log;
    if (sysctlbyname("kern.touch_log", &log, &size, NULL, 0)) {
        if (errno == ENXIO) fprintf(stderr, "touch log: off, nothing recorded\n"); else perror("kern.touch_log");
        return 1;
    }
    if (size != sizeof log || log.version != TOUCH_LOG_VERSION || log.size != sizeof log) { fprintf(stderr, "touch log: another version\n"); return 1; }
    static const char *const events[] = {"down", "up", "at", "?"};
    // Newer frames may have gone over the oldest ones while this was copied.
    const uint32_t first = log.count > TOUCH_LOG_FRAMES ? log.count - TOUCH_LOG_FRAMES + 8 : 0;
    uint64_t before = 0;
    for (uint32_t n = first; n < log.count; ++n) {
        const struct touch_log_frame *f = &log.frame[n % TOUCH_LOG_FRAMES];
        printf("%.4f %+8.1f ms %s", f->ns / 1e9, before ? (f->ns - before) / 1e6 : 0, f->flags & TOUCH_LOG_LATCHED ? "new" : "-  ");
        before = f->ns;
        if (f->flags & TOUCH_LOG_RESTARTED) printf("  panel restarted");
        else printf("  type %u n %u", f->type, f->count);
        for (unsigned i = 0; i < f->fingers && i < TOUCH_LOG_FINGERS; ++i)
            printf("  | %u %s %.4f %.4f", f->finger[i].id, events[f->finger[i].event & 3], f->finger[i].x / 16.0, f->finger[i].y / 16.0);
        printf("%s%s\n", f->flags & TOUCH_LOG_CHECKSUM ? "  CHECKSUM" : "", f->flags & TOUCH_LOG_LEFT_OUT ? "  LEFT OUT" : "");
    }
    fprintf(stderr, "touch log: %u frames, %s", log.count, log.until_ns > log.now_ns ? "on" : "ended");
    if (log.until_ns > log.now_ns) fprintf(stderr, " for %.0f s more", (log.until_ns - log.now_ns) / 1e9);
    fprintf(stderr, "\n");
    return 0;
}

int main(int argc, char **argv) { @autoreleasepool {
    const char *verb = argc > 1 ? argv[1] : "";
    signal(SIGPIPE, SIG_DFL);
    if (!strcmp(verb, "dmesg")) return dmesg(argc > 2 && !strcmp(argv[2], "-f"));
    if (!strcmp(verb, "top")) return top(argc > 2 ? MAX(0.1, atof(argv[2])) : 2, argc > 3 ? atoi(argv[3]) : 25);
    if (!strcmp(verb, "shot") && argc == 3) return shot(argv[2]);
    if (!strcmp(verb, "oslog")) return oslog(argc > 2 ? argv[2] : NULL);
    if (!strcmp(verb, "stop") && argc == 3) return each(argv[2], SIGTERM);
    if (!strcmp(verb, "pid") && argc == 3) return each(argv[2], 0);
    if (!strcmp(verb, "stacks") && (argc == 4 || argc == 5 || (argc == 6 && !strcmp(argv[5], "main")))) return stacks(argv[2], MIN(MAX(0.1, atof(argv[3])), 120), argc >= 5 ? MAX(0.5, atof(argv[4])) : 2, argc == 6);
    if (!strcmp(verb, "profile") && argc >= 4) {
        bool calls = false, kernel = false;
        int n = argc;
        for (; n > 4; --n) {
            if (!strcmp(argv[n - 1], "calls")) calls = true;
            else if (!strcmp(argv[n - 1], "kernel")) kernel = true;
            else break;
        }
        if (n == 4 || (n == 5 && atoi(argv[4]) >= 100)) return profile(argv[2], MIN(MAX(0.1, atof(argv[3])), 120), n == 5 ? (uint32_t)atoi(argv[4]) : 1000, calls, kernel);
    }
    if (!strcmp(verb, "cpu") && argc <= 3) return cpu_test(argc > 2 ? argv[2] : NULL);
    if (!strcmp(verb, "maps") && (argc == 3 || argc == 4)) return maps(argv[2], argc > 3 ? argv[3] : NULL);
    if (!strcmp(verb, "brightness") && argc <= 4) return brightness(argc > 2 ? argv[2] : NULL, argc > 3 ? argv[3] : NULL);
    if (!strcmp(verb, "may-write") && argc == 4) return may_write(atoi(argv[2]), argv[3]);
    if (!strcmp(verb, "sysctl") && argc == 4) { int failed = set_kernel_value(argv[2], argv[3]); return failed ? failed : kernel_value(argv[2]); }
    if (!strcmp(verb, "sysctl") && argc == 3) return kernel_value(argv[2]);
    if (!strcmp(verb, "touch-log") && argc <= 4) return touch_log(argc > 2 ? argv[2] : NULL, argc > 3 ? argv[3] : NULL);
    if (!strcmp(verb, "busy") && argc == 2) return busy();
    if (!strcmp(verb, "wired") && argc == 2) return wired();
    if (!strcmp(verb, "reboot-bootloader") && argc == 2) return reboot_bootloader();
    if (!strcmp(verb, "boot-cell") && argc == 2) return boot_reset(0);
    if (!strcmp(verb, "panic-restart") && argc == 3 && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off")))
        return boot_reset(argv[2][1] == 'n' ? BOOT_RESET_WATCHDOG_ON : BOOT_RESET_WATCHDOG_OFF);
    if (!strcmp(verb, "start-guard") && (argc == 2 || (argc == 3 && !strcmp(argv[2], "off")))) return start_guard(argc == 3);
    if (!strcmp(verb, "panic-test") && argc <= 3) return panic_test(argc == 3 ? argv[2] : NULL);
    if (!strcmp(verb, "activation") && argc == 2) return activation();
    if (!strcmp(verb, "lab-driver") && (argc == 2 || (argc == 3 && !strcmp(argv[2], "approve")))) return lab_driver(argc == 3);
    fprintf(stderr, "usage: unixnu-live dmesg [-f] | top [SECONDS] [ROWS] | shot FILE.png | oslog [PROCESS] | stop NAME | pid NAME | stacks PROCESS SECONDS [MS [main]] | profile PROCESS SECONDS [US] [calls] [kernel] | cpu [PROCESS] | maps PROCESS [TEXT] | brightness [LEVEL | raw 10..4095 | panel-restart] | may-write PID FILE | touch-log [on SECONDS | off] | sysctl NAME [VALUE] | busy | wired | reboot-bootloader | boot-cell | panic-restart on|off | start-guard [off] | panic-test now | activation | lab-driver [approve]\n");
    return 64;
}}
