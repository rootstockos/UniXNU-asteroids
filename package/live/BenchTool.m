// SPDX-License-Identifier: BSD-2-Clause-Patent
// unixnu-bench: controlled UI tests on a lab image (package/BenchProbe.h has the kernel side). For root.
//   state                          lock screen, display, the application in front
//   stats                          the counters, as one line of JSON
//   tap X Y [MS]                   one tap (panel pixels, 1080 x 2392)
//   swipe X1 Y1 X2 Y2 MS [HOLD]    one swipe; the finger rests HOLD ms before it lifts
//   pinch X Y FROM TO MS [STAY]    two fingers above each other around X, Y; their distance goes from FROM to TO. The lower one lifts
//                                  first, the upper one stays STAY ms longer. "pinch-old" numbers the fingers from 0 as the touch driver
//                                  once did, to see its fault next to the repair: the staying finger is lifted at 0,0 and put down again
//   key home|power|up|down [MS]    one press, 100 ms, the power key 250: iOS drops a keyboard's power key that is let go within 150 ms
//                                  (IOHIDKeyboardFilter, LockKeyDelay), and SpringBoard takes 400 ms for a long press. A third press of the
//                                  power key within 5 s is refused (64): quick presses place an emergency call
//   pin GPU CPU0 CPU4 CPU7 SECONDS hold clocks in MHz (0: automatic); "pin 0" lets go. The thermal limits stay in force
//   governor BOOST_LEVEL BOOST_MS FLOOR CEILING UP TARGET SECONDS
//                                  the GPU governor's settings for that long (levels: 3 = 510, 6 = 763, 7 = 895, 8 = 960, 9 = 1050 MHz;
//                                  boost level 0: the ceiling; UP and TARGET in %). "governor 0" goes back to the image's own, "governor"
//                                  shows what is in force
//   count PROCESS where|often SECONDS
//                                  where the time of its main thread goes, from the cores' own counters (package/ThreadCounters.h). While it
//                                  is on, "measure" writes every stretch of app code from the gesture to 600 ms after the finger lifts.
//                                  "count 0" ends it, "count" shows the counters and what each core says, "count cost" what it costs here
//   wake                           display on and past a lock screen without a passcode: one press of the power key, up to 4 s for the
//                                  display, then the swipes. Ends with 4 if the display stays off, with 3 if the phone stays locked
//   awake SECONDS                  keep system and display awake that long: power assertions, and a tap on the status bar if nothing
//                                  touched the screen for 20 s. Ends with this program
//   run FILE                       the lines of FILE, awake; one line of JSON per measured gesture:
//       measure LABEL ROUND WINDOW_MS APP|- tap|swipe|pinch ...    APP: the process that must be in front afterwards, -: none of the kind
//       tap|swipe|key ...     sleep MS     pin ...     governor ...     count ...     wake
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "BenchProbe.h"
#include "ThreadCounters.h"

int proc_name(int pid, void *buffer, uint32_t size);
struct counts { struct counts_state s; struct counts_stretch ring[COUNTS_RING]; uint32_t after; };
#ifdef BENCH_STANDIN
#include "bench_standin.h"        // tests/run.sh: a pretended kernel and screen, to test this program on the build Mac
#else
struct priority_entry { pid_t pid; int32_t priority; uint64_t user_data; int32_t limit; uint32_t state; };   // sys/kern_memorystatus.h
int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
static int kernel_set(const char *name, void *value, size_t size) { return sysctlbyname(name, NULL, NULL, value, size); }
static int kernel_stats(struct bench_stats *s) {
    size_t size = sizeof *s;
    if (sysctlbyname("kern.bench_stats", s, &size, NULL, 0)) return -1;
    if (size == sizeof *s && s->version == BENCH_VERSION && s->size == sizeof *s) return 0;
    errno = EPROTONOSUPPORT;
    return -1;
}
static int kernel_counts(struct counts *c) {
    size_t size = sizeof *c;
    if (sysctlbyname("kern.bench_counters", c, &size, NULL, 0)) return -1;
    if (size == sizeof *c && c->s.version == COUNTS_VERSION && c->s.size == sizeof c->s && c->s.ring == COUNTS_RING) return 0;
    errno = EPROTONOSUPPORT;
    return -1;
}
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int size);
// The thread a process began with: thread numbers only grow.
static uint64_t main_thread(int pid) {
    static uint64_t ids[4096];
    const int n = proc_pidinfo(pid, 28 /* PROC_PIDLISTTHREADIDS */, 0, ids, sizeof ids) / (int)sizeof *ids;
    uint64_t first = 0;
    for (int i = 0; i < n; ++i) if (ids[i] && (!first || ids[i] < first)) first = ids[i];
    return first;
}
// A darwin notification's value: what SpringBoard says about its lock screen. -1 unknown.
static int told(const char *name) {
    int token; uint64_t value = 0;
    if (notify_register_check(name, &token) != NOTIFY_STATUS_OK) return -1;
    const bool ok = notify_get_state(token, &value) == NOTIFY_STATUS_OK;
    notify_cancel(token);
    return ok ? (int)value : -1;
}
static int locked(void) { return told("com.apple.springboard.lockstate"); }
static int blanked(void) { return told("com.apple.springboard.hasBlankedScreen"); }
static int priorities(struct priority_entry *rows, int most) {
    const int size = memorystatus_control(1 /* MEMORYSTATUS_CMD_GET_PRIORITY_LIST */, 0, 0, rows, most * sizeof *rows);
    return size > 0 ? size / (int)sizeof *rows : -1;
}
#endif
#define FOREGROUND 100            // JETSAM_PRIORITY_FOREGROUND of this kernel

static struct priority_entry rows[2048];         // the kernel refuses a buffer of more than 64 KiB
_Static_assert(sizeof rows <= 65536, "MEMORYSTATUS_BUFFERSIZE_MAX");
// Names of the processes at the foreground priority, as a JSON list; null if the kernel does not tell.
static NSString *front(void) {
    const int n = priorities(rows, 2048);
    if (n < 0) return @"null";
    NSMutableArray *names = [NSMutableArray new];
    for (int i = 0; i < n; ++i) {
        char name[64] = {0};
        if (rows[i].priority == FOREGROUND && proc_name(rows[i].pid, name, sizeof name) > 0) [names addObject:@(name) ?: @"?"];
    }
    return [[NSString alloc] initWithData:[NSJSONSerialization dataWithJSONObject:names options:0 error:NULL] encoding:NSUTF8StringEncoding];
}

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static void pause_ms(double ms) { if (ms > 0) usleep((useconds_t)(ms * 1000)); }
static bool stats(struct bench_stats *s) {
    if (!kernel_stats(s)) return true;
    fprintf(stderr, "kern.bench_stats: %s%s\n", strerror(errno), errno == ENOENT ? " (this image's kernel has no UI tests)" : "");
    return false;
}

static bool parse_touch(char **word, int words, struct bench_touch *t) {
    *t = (struct bench_touch){.version = BENCH_VERSION};
    if (words >= 3 && !strcmp(word[0], "tap")) {
        t->kind = BENCH_TAP; t->x1 = atoi(word[1]); t->y1 = atoi(word[2]); t->ms = words > 3 ? atoi(word[3]) : 60;
    } else if (words >= 6 && !strcmp(word[0], "swipe")) {
        t->kind = BENCH_SWIPE; t->x1 = atoi(word[1]); t->y1 = atoi(word[2]); t->x2 = atoi(word[3]); t->y2 = atoi(word[4]);
        t->ms = atoi(word[5]); t->hold_ms = words > 6 ? atoi(word[6]) : 0;
    } else if (words >= 6 && (!strcmp(word[0], "pinch") || !strcmp(word[0], "pinch-old"))) {
        t->kind = word[0][5] ? BENCH_PINCH_OLD : BENCH_PINCH; t->x1 = atoi(word[1]); t->y1 = atoi(word[2]); t->x2 = atoi(word[3]); t->y2 = atoi(word[4]);
        t->ms = atoi(word[5]); t->hold_ms = words > 6 ? atoi(word[6]) : 0;
    } else if (words >= 2 && !strcmp(word[0], "key")) {
        static const char *const names[] = {"home", "power", "up", "down"};
        t->kind = BENCH_KEY;
        for (int i = 0; i < 4; ++i) if (!strcmp(word[1], names[i])) t->x1 = 1 << i;
        t->ms = words > 2 ? atoi(word[2]) : t->x1 == BENCH_KEY_POWER ? 250 : 100;
    } else return false;
    return bench_touch_valid(t);
}
// iOS places an emergency call after 5, on some settings 3, quick presses of the side button. So the third press within 5 s of the first is
// refused, whoever asked for the others: each run of this tool leaves the times of the last two in a file. Without the file there is no press.
static int power_allowed(void) {
    uint64_t last[2] = {0, 0}, now;
    const char *path = getenv("BENCH_POWER_FILE") ?: "/private/var/tmp/unixnu-bench-power";
    const int f = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (f < 0 || flock(f, LOCK_EX)) { fprintf(stderr, "%s: %s: no press without it\n", path, strerror(errno)); if (f >= 0) close(f); return 1; }
    if (pread(f, last, sizeof last, 0) != sizeof last) last[0] = last[1] = 0;
    now = now_ns();
    // A time still to come is from before a restart: the clock begins at the start of the phone.
    const bool quick = last[0] && last[0] <= now && last[1] <= now && now - last[0] < 5000000000ull;
    int e = quick ? 64 : 0;
    if (quick) fprintf(stderr, "not a third press of the power key within 5 s: quick presses place an emergency call\n");
    else {
        const uint64_t next[2] = {last[1] <= now ? last[1] : 0, now};
        if (pwrite(f, next, sizeof next, 0) != sizeof next) { fprintf(stderr, "%s: %s: no press without it\n", path, strerror(errno)); e = 1; }
    }
    close(f);
    return e;
}
// Plays one gesture and waits for the finger-up. 0, or an exit status.
static int play(char **word, int words, struct bench_stats *after) {
    struct bench_touch t;
    if (!parse_touch(word, words, &t)) { fprintf(stderr, "not a gesture on this screen: %s\n", words ? word[0] : ""); return 64; }
    const int refused = t.kind == BENCH_KEY && t.x1 == BENCH_KEY_POWER ? power_allowed() : 0;
    if (refused) return refused;
    if (kernel_set("kern.bench_touch", &t, sizeof t)) { fprintf(stderr, "kern.bench_touch: %s\n", strerror(errno)); return 1; }
    if (t.kind == BENCH_KEY) return 0;
    const uint64_t limit = now_ns() + (t.ms + t.hold_ms + 2000ull) * 1000000;
    do {
        pause_ms(5);
        if (!stats(after)) return 1;
        if (after->gesture_state == BENCH_IDLE) return 0;
    } while (now_ns() < limit);
    fprintf(stderr, "the touch thread did not finish the gesture\n");
    return 1;
}
static int pin(char **word, int words) {
    struct bench_pin p = {.version = BENCH_VERSION};
    if (words == 6) {
        p.gpu_mhz = atoi(word[1]);
        for (int i = 0; i < 3; ++i) p.cpu_mhz[i] = atoi(word[2 + i]);
        p.lease_ms = atoi(word[5]) * 1000;
    } else if (words != 2 || strcmp(word[1], "0")) { fprintf(stderr, "pin GPU CPU0 CPU4 CPU7 SECONDS, or pin 0\n"); return 64; }
    if (!bench_pin_valid(&p)) { fprintf(stderr, "GPU up to %u MHz, at most %u s\n", BENCH_MAX_GPU_MHZ, BENCH_MAX_LEASE_MS / 1000); return 64; }
    if (kernel_set("kern.bench_pin", &p, sizeof p)) { fprintf(stderr, "kern.bench_pin: %s\n", strerror(errno)); return 1; }
    return 0;
}

static int governor(char **word, int words) {
    static struct bench_stats s;
    struct bench_governor g = {.version = BENCH_VERSION};
    if (words == 1) {
        if (!stats(&s)) return 1;
        const struct bench_governor *n = &s.governor;
        printf("governor %u %u %u %u %u %u: %s", n->boost_level, n->boost_ms, n->floor, n->ceiling, n->up, n->target, n->lease_ms ? "" : "the image's own\n");
        if (n->lease_ms) printf("%u s left\n", n->lease_ms / 1000);
        return 0;
    }
    if (words == 8) {
        uint32_t *const to[] = {&g.boost_level, &g.boost_ms, &g.floor, &g.ceiling, &g.up, &g.target, &g.lease_ms};
        for (int i = 0; i < 7; ++i) {
            char *end;
            const long v = strtol(word[1 + i], &end, 10);
            if (*end || end == word[1 + i] || v < 0 || v > 7200) { fprintf(stderr, "governor: not a number from 0 to 7200: %s\n", word[1 + i]); return 64; }
            *to[i] = (uint32_t)v;
        }
        g.lease_ms *= 1000;
    }
    if ((words == 8) == bench_governor_off(&g) || !bench_governor_valid(&g) || (words != 8 && (words != 2 || strcmp(word[1], "0")))) {
        fprintf(stderr, "governor BOOST_LEVEL(0-9) BOOST_MS(0-5000) FLOOR(1-9) CEILING(FLOOR-9) UP(50-100) TARGET(30-95) SECONDS(1-7200), or governor 0\n");
        return 64;
    }
    if (kernel_set("kern.bench_governor", &g, sizeof g)) { fprintf(stderr, "kern.bench_governor: %s\n", strerror(errno)); return 1; }
    return 0;
}

// Held by this process: powerd drops them when it ends, and by itself after `seconds`.
static void stay_awake(int seconds) {
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    int (*create)(CFDictionaryRef, uint32_t *) = iokit ? dlsym(iokit, "IOPMAssertionCreateWithProperties") : NULL;
    for (NSString *type in @[@"PreventUserIdleSystemSleep", @"PreventUserIdleDisplaySleep", @"NetworkClientActive"]) {
        uint32_t id = 0;
        const int error = create ? create((__bridge CFDictionaryRef)@{@"AssertType": type, @"AssertName": @"UniXNU UI test", @"AssertLevel": @255,
                                                                     @"TimeoutSeconds": @(seconds)}, &id) : -1;
        if (error) fprintf(stderr, "no power assertion %s (%x)\n", type.UTF8String, error);
    }
}
static int wake(void) {
    struct bench_stats s;
    if (blanked() == 1) {         // one press only: a second one could switch a slow display off again
        char *w[] = {"key", "power"};
        const int e = play(w, 2, &s);
        if (e) return e;
        for (const uint64_t end = now_ns() + 4000000000ull; blanked() == 1 && now_ns() < end;) pause_ms(50);
        if (blanked() != 1) pause_ms(1200);
    }
    for (int i = 0; i < 3 && blanked() != 1 && locked() == 1; ++i) {
        char *w[] = {"swipe", "540", "2388", "540", "1000", "180"};
        const int e = play(w, 6, &s);
        if (e) return e;
        pause_ms(1200);
    }
    if (blanked() == 1) { fprintf(stderr, "the display stays off\n"); return 4; }
    if (locked() == 1) { fprintf(stderr, "the phone stays locked: unlock it by hand\n"); return 3; }
    return 0;
}
static int awake(int seconds) {
    struct bench_stats s;
    stay_awake(seconds);
    uint32_t reports = 0;
    uint64_t touched = 0;
    for (const uint64_t end = now_ns() + seconds * 1000000000ull; now_ns() < end; pause_ms(1000)) {
        if (!stats(&s)) return 1;
        if (s.touch_reports != reports) { reports = s.touch_reports; touched = now_ns(); }
        if (now_ns() - touched < 20000000000ull) continue;
        char *w[] = {"tap", "540", "12", "40"};
        const int e = play(w, 4, &s);
        if (e) return e;
        reports = 0;
    }
    return 0;
}

static void list32(const char *name, const uint32_t *after, const uint32_t *before, int n) {
    printf(",\"%s\":[", name);
    for (int i = 0; i < n; ++i) printf("%s%u", i ? "," : "", after[i] - (before ? before[i] : 0));
    printf("]");
}
static const struct counts_group *counting;      // the group `count` turned on
static struct counts counted;
static bool counts(void) {                       // false: errno says why
    if (!kernel_counts(&counted)) return true;
    const int error = errno;
    fprintf(stderr, "kern.bench_counters: %s\n", errno == ENXIO ? "nothing counted since the start" : errno == ENOENT || errno == ENOTSUP ? "this image's kernel cannot count" : strerror(errno));
    errno = error;
    return false;
}
static int count_order(uint64_t tid, const struct counts_group *group, uint32_t lease_ms) {
    struct counts_order o = {.version = COUNTS_VERSION, .tid = tid, .lease_ms = tid ? lease_ms : 0};
    if (tid) memcpy(o.events, group->events, sizeof o.events);
    if (!kernel_set("kern.bench_counters", &o, sizeof o)) return 0;
    fprintf(stderr, "kern.bench_counters: %s\n", errno == ENOENT || errno == ENOTSUP ? "this image's kernel cannot count" : strerror(errno));
    return 1;
}
// Ends the counting. Settings that somebody changed in between make the numbers worthless.
static int count_end(void) {
    if (!counting) return 0;
    counting = NULL;
    if (count_order(0, NULL, 0)) return 1;
    if (!counts()) return errno != ENXIO;
    int error = 0;
    for (unsigned i = 0; i < COUNTS_CPUS; ++i) if (counted.s.status[i] == COUNTS_CHANGED) { fprintf(stderr, "core %u: %s\n", i, counts_status_text(COUNTS_CHANGED)); error = 1; }
    return error;
}
static double call_ns(void) {                    // the smallest way into the kernel and back, the best of five
    double best = 1e9;
    for (int k = 0; k < 5; ++k) {
        const uint64_t start = now_ns();
        for (int i = 0; i < 40000; ++i) (void)getppid();
        best = MIN(best, (now_ns() - start) / 40000.);
    }
    return best;
}
static int count_cost(void) {
    uint64_t me = 0;
    pthread_threadid_np(NULL, &me);
    if (count_order(0, NULL, 0)) return 1;
    const double off = call_ns();
    if (count_order(UINT64_MAX, &counts_groups[0], 60000)) return 1;     // nobody has this number
    const double other = call_ns();
    if (count_order(me, &counts_groups[0], 60000)) return 1;
    const double self = call_ns();
    if (count_order(0, NULL, 0)) return 1;
    printf("a system call: %.0f ns off, %.0f ns while another thread is counted, %.0f ns in the counted thread\n", off, other, self);
    return 0;
}
static int count(char **word, int words) {
    if (words == 1) {
        if (!counts()) return 1;
        printf("counting %s, %u s left, %u stretches\n", counted.s.tid ? "on" : "off", counted.s.lease_ms / 1000, counted.s.count);
        for (unsigned g = 0; g < COUNTS_GROUPS; ++g) {
            printf("%s%s\n", counts_groups[g].name, memcmp(counted.s.events, counts_groups[g].events, sizeof counted.s.events) ? "" : " (the last one asked for)");
            for (unsigned i = 0; i < COUNTS_EVENTS; ++i) printf("  0x%04x %-24s %s\n", counts_groups[g].events[i], counts_groups[g].names[i], counts_groups[g].meanings[i]);
        }
        for (unsigned i = 0; i < COUNTS_CPUS; ++i) printf("core %u, id %08x: %s\n", i, counted.s.cpu_id[i], counts_status_text(counted.s.status[i]));
        return 0;
    }
    if (words == 2 && !strcmp(word[1], "0")) { counting = &counts_groups[0]; return count_end(); }
    if (words == 2 && !strcmp(word[1], "cost")) return count_cost();
    const struct counts_group *group = NULL;
    for (unsigned g = 0; words == 4 && g < COUNTS_GROUPS; ++g) if (!strcmp(word[2], counts_groups[g].name)) group = &counts_groups[g];
    const int seconds = words == 4 ? atoi(word[3]) : 0;
    if (!group || seconds < 1 || seconds > (int)COUNTS_MAX_LEASE_MS / 1000) { fprintf(stderr, "count PROCESS where|often SECONDS (up to %u), count 0, count cost or count\n", COUNTS_MAX_LEASE_MS / 1000); return 64; }
    const int n = priorities(rows, 2048);
    int pid = 0;
    for (int i = 0; i < n; ++i) {
        char name[64] = {0};
        if (proc_name(rows[i].pid, name, sizeof name) > 0 && !strcmp(name, word[1])) pid = rows[i].pid;
    }
    const uint64_t tid = pid ? main_thread(pid) : 0;
    if (!tid) { fprintf(stderr, "no process %s\n", word[1]); return 1; }
    if (count_order(tid, group, seconds * 1000)) return 1;
    counting = group;
    if (!counts()) return 1;
    for (unsigned i = 0; i < COUNTS_CPUS; ++i) if (counted.s.status[i] != COUNTS_READY) fprintf(stderr, "core %u: %s\n", i, counts_status_text(counted.s.status[i]));
    return 0;
}
// The stretches of app code from `from` to `to`: [start, length, core, counted, kernel time before it, cycles, six events], in ns from `zero`;
// the kernel time counts from the first one listed.
static bool stretches(uint64_t from, uint64_t to, uint64_t zero) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    #define NS(t) ((uint64_t)((__uint128_t)(t) * base.numer / base.denom))
    if (!counts()) return false;
    const uint32_t before = counted.s.count, after = counted.after;
    printf(",\"counts\":{\"group\":\"%s\",\"on\":%s", counting->name, counted.s.tid ? "true" : "false");
    printf(",\"events\":[");
    for (unsigned i = 0; i < COUNTS_EVENTS; ++i) printf("%s%u", i ? "," : "", counted.s.events[i]);
    printf("]");
    list32("status", counted.s.status, NULL, COUNTS_CPUS); list32("cpu_id", counted.s.cpu_id, NULL, COUNTS_CPUS);
    printf(",\"stretches\":[");
    bool some = false;
    uint64_t kernel = 0;
    for (uint32_t n = after > COUNTS_RING ? after - COUNTS_RING : 0; n < before; ++n) {
        const struct counts_stretch *s = &counted.ring[n % COUNTS_RING];
        if (!counts_whole(n, before, after, s->number)) continue;
        const uint64_t start = NS(s->start), length = NS(s->length);
        if (start + length < from || start > to) continue;
        if (!some) kernel = s->kernel;
        printf("%s[%lld,%llu,%u,%u,%llu,%u", some ? "," : "", (long long)(start - zero), length, s->cpu, s->counted, NS(s->kernel - kernel), s->cycles);
        for (unsigned i = 0; i < COUNTS_EVENTS; ++i) printf(",%u", s->events[i]);
        printf("]"); some = true;
    }
    const struct counts_stretch *oldest = &counted.ring[(after + 1) % COUNTS_RING];
    printf("],\"lost\":%s}", after >= COUNTS_RING && NS(oldest->start) > from ? "true" : "false");
    return true;
}

static void list64(const char *name, const uint64_t *after, const uint64_t *before, int n) {
    printf(",\"%s\":[", name);
    for (int i = 0; i < n; ++i) printf("%s%llu", i ? "," : "", after[i] - (before ? before[i] : 0));
    printf("]");
}
// Frames after `from`, microseconds relative to `zero`.
static void frames(const char *name, const uint64_t *ring, uint32_t count, uint64_t from, uint64_t zero) {
    printf(",\"%s\":[", name);
    bool some = false;
    for (uint32_t i = count > BENCH_FRAMES ? count - BENCH_FRAMES : 0; i < count; ++i) {
        const uint64_t t = ring[i % BENCH_FRAMES];
        if (t < from) continue;
        printf("%s%lld", some ? "," : "", ((long long)(t - zero)) / 1000); some = true;
    }
    printf("]");
}
// GPU jobs that finished after `from`: [given to the GPU, finished].
static void jobs(const struct bench_stats *s, uint64_t from, uint64_t zero) {
    printf(",\"jobs_us\":[");
    bool some = false;
    for (uint32_t i = s->jobs > BENCH_JOBS ? s->jobs - BENCH_JOBS : 0; i < s->jobs; ++i) {
        const uint64_t *t = s->job_ns[i % BENCH_JOBS];
        if (t[1] < from) continue;
        printf("%s[%lld,%lld]", some ? "," : "", ((long long)(t[0] - zero)) / 1000, ((long long)(t[1] - zero)) / 1000); some = true;
    }
    printf("]");
}
// The counters of b minus those of a (a NULL: since boot).
static void counters(const struct bench_stats *a, const struct bench_stats *b) {
    static const struct bench_stats zero;
    if (!a) a = &zero;
    printf("\"now_ns\":%llu,\"ns\":%llu,\"presents\":%u,\"submits\":%u,\"touch_reports\":%u", b->now_ns, b->now_ns - a->now_ns,
           b->presents - a->presents, b->submits - a->submits, b->touch_reports - a->touch_reports);
    list32("display", b->display, a->display, 14);
    list64("gpu_level_ns", b->gpu_level_ns, a->gpu_level_ns, 16); list32("gpu_level_mhz", b->gpu_level_mhz, NULL, 16);
    printf(",\"gpu_busy_ns\":%llu,\"gpu_changes\":%u", b->gpu_busy_ns - a->gpu_busy_ns, b->gpu_changes - a->gpu_changes);
    printf(",\"gpu_mc\":%d,\"cpu_mc\":%d,\"thermal_cap\":%d", b->thermal[2], b->thermal[4], b->thermal[8]);
    printf(",\"cpu_ns\":%llu", b->cpu_ns - a->cpu_ns);
    list64("cpu_mhz_ns", b->cpu_mhz_ns, a->cpu_mhz_ns, 3); list64("cpu_busy_ns", b->cpu_busy_ns, a->cpu_busy_ns, 3);
    list32("cpu_throttle", b->cpu_throttle, NULL, 9);
    printf(",\"pin\":[%u,%u,%u,%u]", b->pin_gpu_mhz, b->pin_cpu_mhz[0], b->pin_cpu_mhz[1], b->pin_cpu_mhz[2]);
    const struct bench_governor *g = &b->governor;
    printf(",\"governor\":[%u,%u,%u,%u,%u,%u],\"governor_held\":%s", g->boost_level, g->boost_ms, g->floor, g->ceiling, g->up, g->target, g->lease_ms ? "true" : "false");
    list32("passes", b->passes, a->passes, 32);
    printf(",\"processes\":[");
    bool some = false;
    for (int i = 0; i < 8; ++i) {
        const struct bench_process *p = &b->processes[i], *old = NULL;
        for (int k = 0; k < 8 && !old; ++k) if (a->processes[k].pid == p->pid && !strcmp(a->processes[k].name, p->name)) old = &a->processes[k];
        const uint32_t jobs = p->jobs - (old ? old->jobs : 0);
        if (!jobs || p->jobs < (old ? old->jobs : 0)) continue;
        char name[sizeof p->name]; int n = 0;
        for (const char *c = p->name; *c && n < (int)sizeof name - 1; ++c) if (*c >= ' ' && *c < 127 && *c != '"' && *c != '\\') name[n++] = *c;
        name[n] = 0;
        printf("%s[%u,\"%s\",%u,%u,%u,%u,%u]", some ? "," : "", p->pid, name, jobs, p->us - (old ? old->us : 0), p->over8 - (old ? old->over8 : 0),
               p->over16 - (old ? old->over16 : 0), p->longest);
        some = true;
    }
    printf("]");
}
// measure LABEL ROUND WINDOW_MS APP gesture...
static int measure(char **word, int words) {
    static struct bench_stats before, after;
    if (words < 6) { fprintf(stderr, "measure LABEL ROUND WINDOW_MS APP|- tap|swipe|pinch ...\n"); return 64; }
    // Up to 600 ms for the picture before this one to settle. Something that always moves (the clock's icon) shows as "ambient".
    if (!stats(&before)) return 1;
    for (int i = 0; i < 30; ++i) {
        const uint64_t last = before.presents ? before.present_ns[(before.presents - 1) % BENCH_FRAMES] : 0;
        if (before.now_ns - last > 100000000ull) break;
        pause_ms(20);
        if (!stats(&before)) return 1;
    }
    int ambient = 0;
    for (uint32_t i = 0; i < BENCH_FRAMES && i < before.presents; ++i) ambient += before.present_ns[i] + 300000000ull > before.now_ns;
    const int error = play(word + 5, words - 5, &after);
    if (error) return error;
    const uint64_t start = after.gesture_start_ns, end = after.gesture_end_ns, window = strtoull(word[3], NULL, 10) * 1000000;
    const uint32_t points = after.gesture_points, result = after.gesture_result;
    if (result == BENCH_DONE) {
        const uint64_t t = now_ns();
        if (start + window > t) pause_ms((start + window - t) / 1e6);
    }
    if (!stats(&after)) return 1;
    const uint64_t zero = start ?: after.now_ns;
    printf("{\"label\":\"%s\",\"round\":%d,\"start_ns\":%llu,\"finger_ms\":%.1f,\"window_ms\":%.1f,\"points\":%u,\"real_finger\":%s,\"ambient\":%d,"
           "\"locked\":%d,\"blanked\":%d,\"expect\":\"%s\",\"front\":%s,\"lost\":%s,",
           word[1], atoi(word[2]), start, start ? (end - start) / 1e6 : 0, (after.now_ns - zero) / 1e6, points, result == BENCH_REAL_FINGER ? "true" : "false",
           ambient, locked(), blanked(), word[4], front().UTF8String, after.presents - before.presents > BENCH_FRAMES ? "true" : "false");
    counters(&before, &after);
    frames("shown_us", after.present_ns, after.presents, start, zero);
    frames("submitted_us", after.submit_ns, after.submits, start, zero);
    jobs(&after, start, zero);
    const bool complete = !counting || stretches(zero, (start ? end : zero) + 600000000ull, zero);
    printf("}\n");
    fflush(stdout);
    return complete ? 0 : 1;
}

static void let_go(int number) {
    struct bench_pin p = {.version = BENCH_VERSION};
    struct bench_governor g = {.version = BENCH_VERSION};
    kernel_set("kern.bench_pin", &p, sizeof p);
    kernel_set("kern.bench_governor", &g, sizeof g);
    if (counting) { struct counts_order o = {.version = COUNTS_VERSION}; kernel_set("kern.bench_counters", &o, sizeof o); }
    _exit(128 + number);
}
static int one(char **word, int words) {
    static struct bench_stats s;
    if (!strcmp(word[0], "measure")) return measure(word, words);
    if (!strcmp(word[0], "sleep") && words == 2) { pause_ms(MIN(atof(word[1]), 60000)); return 0; }
    if (!strcmp(word[0], "pin")) return pin(word, words);
    if (!strcmp(word[0], "governor")) return governor(word, words);
    if (!strcmp(word[0], "count")) return count(word, words);
    if (!strcmp(word[0], "wake")) return wake();
    return play(word, words, &s);
}
static int run_file(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) { perror(path); return 1; }
    signal(SIGINT, let_go); signal(SIGTERM, let_go); signal(SIGHUP, let_go);
    stay_awake(900);
    char line[512];
    int error = 0;
    for (int n = 1; !error && fgets(line, sizeof line, file); ++n) @autoreleasepool {
        char *word[16], *rest = NULL;
        int words = 0;
        for (char *w = strtok_r(line, " \t\n", &rest); w && words < 16; w = strtok_r(NULL, " \t\n", &rest)) word[words++] = w;
        if (!words || word[0][0] == '#') continue;
        if ((error = one(word, words))) fprintf(stderr, "%s:%d: stopped (%d)\n", path, n, error);
    }
    fclose(file);
    char *off[] = {"pin", "0"}, *own[] = {"governor", "0"};
    pin(off, 2); governor(own, 2);
    if (count_end() && !error) error = 1;
    return error;
}

int main(int argc, char **argv) { @autoreleasepool {
    const char *verb = argc > 1 ? argv[1] : "";
    static struct bench_stats s;
    if (!strcmp(verb, "state")) {
        printf("locked %d, display off %d, in front %s\n", locked(), blanked(), front().UTF8String);
        const int n = priorities(rows, 2048);
        for (int i = 0; i < n; ++i) {
            char name[64] = {0};
            if (rows[i].priority >= FOREGROUND - 10 && proc_name(rows[i].pid, name, sizeof name) > 0) printf("  %4d %6d %s\n", rows[i].priority, rows[i].pid, name);
        }
        return n < 0;
    }
    if (!strcmp(verb, "stats")) { if (!stats(&s)) return 1; printf("{"); counters(NULL, &s); printf("}\n"); return 0; }
    if (!strcmp(verb, "awake") && argc == 3 && atoi(argv[2]) > 0) return awake(MIN(atoi(argv[2]), 7200));
    if (!strcmp(verb, "run") && argc == 3) return run_file(argv[2]);
    if (!strcmp(verb, "tap") || !strcmp(verb, "swipe") || !strcmp(verb, "pinch") || !strcmp(verb, "pinch-old") || !strcmp(verb, "key") || !strcmp(verb, "pin") || !strcmp(verb, "governor") || !strcmp(verb, "count") || !strcmp(verb, "wake"))
        return one(argv + 1, argc - 1);
    fprintf(stderr, "usage: bench state | stats | tap X Y [MS] | swipe X1 Y1 X2 Y2 MS [HOLD] | pinch X Y FROM TO MS [STAY] | key home|power|up|down | "
                    "pin GPU CPU0 CPU4 CPU7 SECONDS | pin 0 | governor [0 | BOOST_LEVEL BOOST_MS FLOOR CEILING UP TARGET SECONDS] | count [PROCESS where|often SECONDS | 0 | cost] | wake | awake SECONDS | run FILE\n");
    return 64;
}}
