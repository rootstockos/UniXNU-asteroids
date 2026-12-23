// SPDX-License-Identifier: BSD-2-Clause-Patent
// `profile PROCESS SECONDS [US] [calls] [kernel]`: Apple's own sampler inside the kernel (kperf, over kdebug), for one process.
// Every US (default 1000) microseconds each core that runs a thread of the process marks it, and the thread notes its user stack on its way
// back to the program. Unlike `stacks` nothing
// has to get a turn for it: no gaps while the cores are full. With it every thread switch of the phone: who ran on which core, and how long
// the process's threads waited for one. `calls` adds the process's system calls, page faults and interrupts with their times.
// `kernel` adds the kernel stacks: they are read inside the interrupt, so only with this word.
// Start and stop are a call to all cores that waits for each without limit. A line on stderr before and after each one: with only the first
// of the two, a core does not answer, and the tool cannot be ended any more.
// Nothing changes in the kernel; both parts are switched off again at the end, also on a signal.
// Output: a text head up to the line "events N 56", then N records of 56 bytes (struct event), for profile-names.py.
#define KD_KERN 24                    // KERN_KDEBUG and its operations (bsd/sys/sysctl.h)
enum { KD_ENABLE = 3, KD_SETBUF = 4, KD_SETUP = 6, KD_REMOVE = 7, KD_READTR = 10, KD_THRMAP = 12, KD_SET_TYPEFILTER = 22, KD_BUFWAIT = 23 };
struct kd_event { uint64_t time, arg[4], thread; uint32_t code, cpu; uint64_t unused; };   // kd_buf of arm64
struct event { uint64_t time, arg[4], thread; uint32_t code, cpu; };
_Static_assert(sizeof(struct kd_event) == 64 && sizeof(struct event) == 56, "event layout");
#define CLASS(code) ((code) >> 24)
#define SUBCLASS(code) ((code) >> 16 & 255)
#define NUMBER(code) ((code) >> 2 & 0x3fff)
enum { C_MACH = 1, C_BSD = 4, C_PERF = 37, C_TRACE = 7 };
enum { M_SYNC = 3, M_INTR = 5, M_TIMER = 9, M_CALL = 12, M_VM = 0x30, M_FAULT = 0x32, M_SCHED = 0x40 };

static volatile sig_atomic_t profile_ends;
static void end_profile(int no) { (void)no; profile_ends = 1; }
static int kd(int what, int value, void *buffer, size_t *size) {
    int name[4] = {CTL_KERN, KD_KERN, what, value};
    size_t none = 0;
    return sysctl(name, 4, buffer, size ? size : &none, NULL, 0);
}
static int kperf(const char *name, uint64_t which, uint64_t value) {   // actions and timers are numbered from 1 and 0
    uint64_t pair[2] = {which, value};
    return sysctlbyname(name, NULL, NULL, pair, sizeof pair);
}
static int kperf_one(const char *name, uint32_t value) { return sysctlbyname(name, NULL, NULL, &value, sizeof value); }

struct thread_set { uint64_t id[1024]; int count; };
static bool in_set(const struct thread_set *s, uint64_t id) {
    for (int i = 0; i < s->count; ++i) if (s->id[i] == id) return true;
    return false;
}
static void add_threads(task_read_t task, struct thread_set *s) {
    thread_act_array_t list; mach_msg_type_number_t n = 0;
    if (task_threads(task, &list, &n)) return;
    for (mach_msg_type_number_t i = 0; i < n; ++i) {
        thread_identifier_info_data_t who; mach_msg_type_number_t words = THREAD_IDENTIFIER_INFO_COUNT;
        if (!thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&who, &words) && !in_set(s, who.thread_id) && s->count < 1024) {
            struct thread_extended_info x = {0}; mach_msg_type_number_t size = THREAD_EXTENDED_INFO_COUNT;
            thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&x, &size);
            printf("thread %llu %d %s\n", who.thread_id, x.pth_curpri, x.pth_name[0] ? x.pth_name : "-");   // the main thread is the first
            s->id[s->count++] = who.thread_id;
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, n * sizeof *list);
}
// Which events are kept: all samples, all switches, and of the rest what threads of the process did or had done to them.
static bool keep_event(const struct kd_event *e, const struct thread_set *s) {
    const uint32_t class = CLASS(e->code), sub = SUBCLASS(e->code);
    if (class == C_PERF) return sub == 2;
    if (class == C_TRACE) return sub == 2;                                   // the kernel's own word that events were lost
    if (class == C_MACH && sub == M_SCHED) {
        const uint32_t number = NUMBER(e->code);
        return number == 0 || number == 2 || (number == 6 && in_set(s, e->arg[0]));   // switch, hand-off, made runnable
    }
    return in_set(s, e->thread);
}
static bool profile_samples;
static int all_cores(bool on) {
    fprintf(stderr, "profile: %s, calling all cores\n", on ? "start" : "stop");
    usleep(200000);                                                      // the line leaves the phone first
    const int failed = kperf_one("kperf.sampling", on), why = errno;
    if (failed) fprintf(stderr, "profile: %s refused: %s\n", on ? "start" : "stop", strerror(why));
    else { fprintf(stderr, "profile: %s, all cores answered\n", on ? "start" : "stop"); profile_samples = on; }
    errno = why;
    return failed;
}
static void profile_off(void) {
    if (profile_samples) all_cores(false); else kperf_one("kperf.sampling", 0);
    kd(KD_ENABLE, 0, NULL, NULL);
    kperf_one("kperf.reset", 1);
    kd(KD_REMOVE, 0, NULL, NULL);
}
static int profile(const char *name, double seconds, uint32_t every_us, bool calls, bool kernel) {
    static int pids[MAX_PIDS]; int n = proc_listallpids(pids, sizeof pids), pid = 0;
    for (int i = 0; i < n && i < MAX_PIDS && !pid; ++i) {
        char have[256] = {0};
        if (proc_name(pids[i], have, sizeof have) > 0 && !strcmp(have, name)) pid = pids[i];
    }
    if (!pid) { fprintf(stderr, "no process %s\n", name); return 1; }
    task_read_t task;
    const kern_return_t refused = pid == getpid() ? (task = mach_task_self(), 0) : task_read_for_pid(mach_task_self(), pid, &task);
    if (refused) { fprintf(stderr, "the kernel does not let us read %s (%d): %s\n", name, pid, mach_error_string(refused)); return 1; }
    mach_timebase_info_data_t base; mach_timebase_info(&base);
    size_t cache_size = 0; const uint64_t cache = (uint64_t)_dyld_get_shared_cache_range(&cache_size);
    printf("profile 1 %s %d\ncache %llx %zx\nclock %u %u\nevery %u\nstacks user%s\n", name, pid, cache, cache_size, base.numer, base.denom, every_us, kernel ? " kernel" : "");
    print_images(task, cache, cache_size);
    static struct thread_set threads;
    add_threads(task, &threads);

    enum { READ = 1 << 16, KERNEL_EVENTS = 300000 };
    const size_t room = 4u << 20;                                            // records; 224 MB at most, used as it fills
    struct event *kept = mmap(NULL, room * sizeof *kept, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    struct kd_event *in = malloc(READ * sizeof *in);
    if (kept == MAP_FAILED || !in) { perror("memory"); return 1; }
    uint8_t filter[8192] = {0};                                              // one bit for each class and subclass
    #define LET(class, sub) filter[((class) << 8 | (sub)) >> 3] |= 1 << ((sub) & 7)
    LET(C_PERF, 2); LET(C_MACH, M_SCHED); LET(C_TRACE, 2);
    if (calls) { LET(C_MACH, M_SYNC); LET(C_MACH, M_INTR); LET(C_MACH, M_TIMER); LET(C_MACH, M_CALL); LET(C_MACH, M_FAULT); LET(C_BSD, M_CALL); }
    size_t filter_size = sizeof filter;
    signal(SIGINT, end_profile); signal(SIGTERM, end_profile); signal(SIGHUP, end_profile);
    const uint64_t period = (uint64_t)every_us * 1000 * base.denom / base.numer;
    const char *step = "kdebug";
    size_t count = 0; bool full = false; int failed = 1;
    if (kd(KD_REMOVE, 0, NULL, NULL) || kd(KD_SETBUF, KERNEL_EVENTS, NULL, NULL) || kd(KD_SETUP, 0, NULL, NULL) ||
        kd(KD_SET_TYPEFILTER, 0, filter, &filter_size)) goto out;
    step = "kperf";
    if (kperf_one("kperf.action.count", 1) || kperf("kperf.action.samplers", 1, kernel ? 4 | 8 : 8) || kperf("kperf.action.filter_by_pid", 1, (uint64_t)pid) ||
        kperf_one("kperf.timer.count", 1) || kperf("kperf.timer.period", 0, period) || kperf("kperf.timer.action", 0, 1)) goto out;
    step = "start";
    if (kd(KD_ENABLE, 1, NULL, NULL) || all_cores(true)) goto out;
    step = "read";
    const uint64_t end = micros() + (uint64_t)(seconds * 1e6);
    struct { uint64_t thread; int32_t valid; char name[20]; } *others = calloc(16384, 32);   // kd_threadmap: every thread of the phone, its process
    size_t others_size = 16384 * 32;
    if (others && !kd(KD_THRMAP, 0, others, &others_size))
        for (int i = 0; i < 16384; ++i) if (others[i].valid) printf("other %llu %.20s\n", others[i].thread, others[i].name);
    free(others);
    for (bool last = false; !last && !full;) {
        last = profile_ends || micros() >= end;
        if (last) { if (all_cores(false)) goto out; kd(KD_ENABLE, 0, NULL, NULL); }
        else usleep(100000);
        add_threads(task, &threads);
        for (;;) {
            size_t got = READ * sizeof *in;                                  // bytes in, records out
            if (kd(KD_READTR, 0, in, &got)) goto out;
            for (size_t i = 0; i < got && !full; ++i) {
                if (!keep_event(&in[i], &threads)) continue;
                if (count == room) { full = true; break; }
                memcpy(&kept[count++], &in[i], sizeof *kept);
            }
            if (got < READ || full) break;
        }
    }
    failed = 0;
out:
    if (failed) fprintf(stderr, "%s: %s\n", step, strerror(errno));
    profile_off();
    if (failed) return 1;
    printf("events %zu %zu\n", count, sizeof *kept);
    fwrite(kept, sizeof *kept, count, stdout);
    fflush(stdout);
    fprintf(stderr, "%zu events%s\n", count, full ? "; the memory for them was full, the recording ends early" : "");
    return ferror(stdout) != 0;
}
