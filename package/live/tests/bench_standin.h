// Counting is pretended too: a millisecond is 700 us of app code, 100 us in the kernel and 200 us asleep, see kernel_counts. COUNTS_REFUSED=1: no
// counters; COUNTS_CHANGED=1: somebody changed them; COUNTS_OLD=1: a kernel without them; COUNTS_NONE=1: no order yet.
// A pretended phone for BenchTool.m on the build Mac: a thread plays the gestures with the kernel's own player and shows frames at 120 Hz
// while something moves. BENCH_SLOW=N drops every Nth frame, BENCH_LOCKED=1 and BENCH_FINGER=1 pretend a lock screen and a real finger.
// BENCH_LOCKED=2: a swipe opens the lock screen, if the display is on. BENCH_DARK=MS: the display is off, the power key switches it MS
// later if it is held for 150 ms, as iOS wants it, and every key and gesture is told.
#include <pthread.h>
#include <mach/mach_time.h>
struct priority_entry { pid_t pid; int32_t priority; uint64_t user_data; int32_t limit; uint32_t state; };
static const struct bench_governor own = {BENCH_VERSION, 0, 1000, 6, 9, 85, 50, 0};
static struct bench_stats fake = {.governor = {BENCH_VERSION, 0, 1000, 6, 9, 85, 50, 0}};
static struct bench_player player;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t moving_until;
static int in_app, keys, opened;
static uint64_t key_ns;
static int knob(const char *name) { return getenv(name) ? atoi(getenv(name)) : 0; }
static uint64_t standin_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static int blanked(void) { return knob("BENCH_DARK") && (keys - (standin_ns() < key_ns + knob("BENCH_DARK") * 1000000ull)) % 2 == 0; }
static int locked(void) { return knob("BENCH_LOCKED") == 2 ? !opened : knob("BENCH_LOCKED"); }
static void *panel(void *unused) {
    (void)unused;
    for (;;) {
        usleep(9000);
        pthread_mutex_lock(&lock);
        int32_t x, y; const uint64_t now = standin_ns();
        const int s = bench_player_step(&player, now, knob("BENCH_FINGER"), &x, &y);
        if (s == BENCH_CONTACT) { if (!fake.gesture_points++) fake.gesture_start_ns = now; if (player.t.kind != BENCH_TAP) moving_until = now + 400000000; ++fake.touch_reports; }
        else if (s != BENCH_KEEP) {
            fake.gesture_end_ns = now; fake.gesture_result = s == BENCH_LOST ? BENCH_REAL_FINGER : BENCH_DONE; fake.gesture_state = BENCH_IDLE;
            if (player.t.kind == BENCH_TAP) { if (player.t.y1 > 40) { in_app = 1; moving_until = now + 500000000; } }   // above: the status bar
            else if (player.t.kind == BENCH_SWIPE && player.t.y1 > 2300) in_app = 0;
        }
        pthread_mutex_unlock(&lock);
    }
}
static void *screen(void *unused) {
    (void)unused;
    for (uint32_t n = 0;; ++n) {
        const uint64_t period = 8333333, now = standin_ns();
        usleep((useconds_t)((period - now % period) / 1000 + 1));
        if (knob("BENCH_SLOW") && n % knob("BENCH_SLOW") == 0) continue;
        pthread_mutex_lock(&lock);
        const uint64_t t = standin_ns();
        if (t < moving_until) {
            fake.submit_ns[fake.submits++ % BENCH_FRAMES] = t - 6000000; fake.present_ns[fake.presents++ % BENCH_FRAMES] = t;
            fake.job_ns[fake.jobs % BENCH_JOBS][0] = t - 12000000; fake.job_ns[fake.jobs++ % BENCH_JOBS][1] = t - 7000000;
            fake.gpu_busy_ns += 5000000; fake.gpu_level_ns[9] += period; fake.gpu_level_mhz[9] = 1050;
            fake.processes[0] = (struct bench_process){65, "backboardd", fake.processes[0].jobs + 1, fake.processes[0].us + 5000 + n % 7 * 100, 0, 0, 9000};
        }
        pthread_mutex_unlock(&lock);
    }
}
static void standin(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    extern void standin_start(void);
    pthread_once(&once, standin_start);
}
void standin_start(void) { pthread_t t; pthread_create(&t, NULL, panel, NULL); pthread_create(&t, NULL, screen, NULL); }
static struct counts_order standin_order;
static int kernel_set(const char *name, void *value, size_t size) {
    (void)size; standin();
    if (!strcmp(name, "kern.bench_pin")) return 0;
    if (!strcmp(name, "kern.bench_counters")) {
        const struct counts_order o = *(struct counts_order *)value;
        if (knob("COUNTS_OLD")) { errno = ENOTSUP; return -1; }
        if (!counts_order_valid(&o)) { errno = EINVAL; return -1; }
        pthread_mutex_lock(&lock); standin_order = o; pthread_mutex_unlock(&lock);
        fprintf(stderr, "stand-in: count %s, event 0x%x, %u ms\n", o.tid ? "on" : "off", o.events[0], o.lease_ms);
        return 0;
    }
    if (!strcmp(name, "kern.bench_governor")) {
        const struct bench_governor g = *(struct bench_governor *)value;
        if (!bench_governor_valid(&g)) { errno = EINVAL; return -1; }
        pthread_mutex_lock(&lock); fake.governor = bench_governor_off(&g) ? own : g; pthread_mutex_unlock(&lock);
        fprintf(stderr, "stand-in: governor %u %u %u %u %u %u, %u ms\n", g.boost_level, g.boost_ms, g.floor, g.ceiling, g.up, g.target, g.lease_ms);
        return 0;
    }
    struct bench_touch t = *(struct bench_touch *)value;
    if (!bench_touch_valid(&t)) { errno = EINVAL; return -1; }
    if (knob("BENCH_DARK")) fprintf(stderr, t.kind == BENCH_KEY ? "stand-in: key, %u ms, display %s\n" : "stand-in: gesture, %u ms, display %s\n", t.ms, blanked() ? "off" : "on");
    if (t.kind == BENCH_KEY) { if (t.x1 == BENCH_KEY_POWER && t.ms >= 150) { ++keys; key_ns = standin_ns(); } return 0; }
    if (t.kind == BENCH_SWIPE && !blanked()) opened = 1;
    pthread_mutex_lock(&lock);
    bench_player_start(&player, &t);
    ++fake.gesture; fake.gesture_state = BENCH_RUNNING; fake.gesture_points = 0; fake.gesture_start_ns = fake.gesture_end_ns = 0;
    pthread_mutex_unlock(&lock);
    return 0;
}
static int kernel_stats(struct bench_stats *s) {
    standin();
    pthread_mutex_lock(&lock); *s = fake; pthread_mutex_unlock(&lock);
    s->version = BENCH_VERSION; s->size = sizeof *s; s->now_ns = standin_ns(); s->thermal[2] = 41000; s->thermal[4] = 45000;
    return 0;
}
// Stretch n begins n ms after the first contact less 50 ms. One in ten runs on core 2 at 1.2 GHz, the rest on 4 to 7 at 2.4 GHz.
// Event i takes (i + 1) % of the cycles. The ring keeps the newest ones up to now.
static int kernel_counts(struct counts *c) {
    static mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    if (knob("COUNTS_OLD")) { errno = ENOTSUP; return -1; }
    if (knob("COUNTS_NONE")) { errno = ENXIO; return -1; }
    memset(c, 0, sizeof *c);
    pthread_mutex_lock(&lock);
    const struct counts_order o = standin_order;
    const uint64_t first = fake.gesture_start_ns ? fake.gesture_start_ns - 50000000 : standin_ns(), now = standin_ns();
    pthread_mutex_unlock(&lock);
    #define MACH(ns) ((uint64_t)((__uint128_t)(ns) * base.denom / base.numer))
    c->s = (struct counts_state){.version = COUNTS_VERSION, .size = sizeof c->s, .tid = o.tid, .ring = COUNTS_RING, .lease_ms = o.lease_ms};
    memcpy(c->s.events, o.events, sizeof o.events);
    for (unsigned i = 0; i < COUNTS_CPUS; ++i) {
        c->s.status[i] = knob("COUNTS_REFUSED") ? COUNTS_REFUSED : knob("COUNTS_CHANGED") && !o.tid && i == 5 ? COUNTS_CHANGED : COUNTS_READY;
        c->s.cpu_id[i] = i < 4 ? 0x411fd801 : 0x411fd811;
    }
    if (!o.tid) return 0;
    for (uint32_t n = 0; first + n * 1000000ull + 700000 < now; ++n) {
        struct counts_stretch *s = &c->ring[n % COUNTS_RING];
        *s = (struct counts_stretch){.start = MACH(first + n * 1000000ull), .length = (uint32_t)MACH(700000), .kernel = MACH(n * 100000ull), .number = n};
        s->cpu = n % 10 ? 4 + n % 4 : 2; s->counted = c->s.status[s->cpu] == COUNTS_READY;
        if (s->counted) {
            s->cycles = s->cpu < 4 ? 840000 : 1680000;
            for (unsigned i = 0; i < COUNTS_EVENTS; ++i) s->events[i] = s->cycles / 100 * (i + 1);
        }
        c->s.count = n + 1;
    }
    c->after = c->s.count;
    return 0;
}
static uint64_t main_thread(int pid) { (void)pid; return 77; }
static int priorities(struct priority_entry *r, int most) { (void)most; r[0] = (struct priority_entry){.pid = getpid(), .priority = in_app ? 100 : 0}; return 1; }
#define proc_name(pid, buffer, size) snprintf(buffer, size, "Preferences")
