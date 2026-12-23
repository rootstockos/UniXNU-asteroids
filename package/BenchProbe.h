// SPDX-License-Identifier: BSD-2-Clause-Patent
// Controlled UI tests of a lab image: a gesture played through the touch panel's own path, the counters around it, and fixed clocks.
// Compiled only into kernels built with UNIXNU_LIVE_ACCESS (build-native-legacy-display-27.py defines ASTEROIDS_BENCH); a release kernel
// has none of it. Shared by the kernel, package/live/BenchTool.m and the host test. All of them are for root only.
//   kern.bench_touch  write struct bench_touch: play one gesture. Panel pixels, portrait (0..1079, 0..2391).
//   kern.bench_pin    write struct bench_pin: hold the clocks for lease_ms; all zero goes back to automatic at once.
//   kern.bench_governor  write struct bench_governor: the GPU governor's settings for lease_ms; all zero goes back to the boot's at once.
//   kern.bench_stats  read struct bench_stats.
//   kern.bench_counters  where one thread's time goes (ThreadCounters.h).
#ifndef ASTEROIDS_BENCH_PROBE_H
#define ASTEROIDS_BENCH_PROBE_H
#include <stdbool.h>
#include <stdint.h>

#define BENCH_VERSION 2u
#define BENCH_W 1080
#define BENCH_H 2392
#define BENCH_FRAMES 512u
#define BENCH_JOBS 512u
#define BENCH_MAX_MS 5000u
#define BENCH_MAX_GPU_MHZ 1050u      // never above, whatever the table offers
#define BENCH_MAX_CPU_MHZ 4000u
#define BENCH_MAX_LEASE_MS 600000u
#define BENCH_MAX_GPU_LEVEL 9u       // 1050 MHz on the 3a; the governor also checks the MHz
#define BENCH_MAX_GOVERNOR_MS 7200000u
#define BENCH_CPU_RELEASE_C 95       // a held CPU clock is let go above this temperature

enum { BENCH_TAP = 1, BENCH_SWIPE = 2, BENCH_KEY = 3, BENCH_PINCH = 4, BENCH_PINCH_OLD = 5 };   // OLD: contacts numbered from 0, the fault to compare with
enum { BENCH_KEY_HOME = 1, BENCH_KEY_POWER = 2, BENCH_KEY_UP = 4, BENCH_KEY_DOWN = 8 };
enum { BENCH_IDLE = 0, BENCH_FILLING = 1, BENCH_READY = 2, BENCH_RUNNING = 3 };          // gesture_state
enum { BENCH_NONE = 0, BENCH_DONE = 1, BENCH_REAL_FINGER = 2 };                          // gesture_result

struct bench_touch {
    uint32_t version, kind;
    int32_t x1, y1, x2, y2;          // a tap uses x1, y1; a key puts its BENCH_KEY bit into x1
    uint32_t ms, hold_ms;            // the movement, then the finger rests at x2, y2 (a swipe's trembles by a pixel) before it lifts
                                     // a pinch: two fingers above each other around x1, y1, their distance goes from x2 to y2; the lower one
                                     // lifts at the end of the movement, the upper one hold_ms later
};
struct bench_pin {
    uint32_t version, gpu_mhz, cpu_mhz[3], lease_ms;   // 0 MHz: automatic. CPU: 0-3, 4-6, 7
};
struct bench_governor {              // GpuDcvs.h has the rules these go into
    uint32_t version, boost_level;   // the level a touch holds; 0: the ceiling
    uint32_t boost_ms, floor, ceiling;
    uint32_t up, target;             // %: busier than `up` goes to the ceiling at once; the level is picked for `target`
    uint32_t lease_ms;
};
struct bench_process {
    uint32_t pid;
    char name[20];
    uint32_t jobs, us, over8, over16, longest;
};
struct bench_stats {
    uint32_t version, size;
    uint64_t now_ns;                                    // every time: nanoseconds of mach_absolute_time (CLOCK_UPTIME_RAW)
    uint32_t gesture, gesture_state, gesture_result, gesture_points;   // gestures accepted so far; the rest is the newest one's
    uint64_t gesture_start_ns, gesture_end_ns;          // first contact and finger-up handed to the HID driver
    uint32_t touch_reports, vsync_hz;
    uint32_t presents, submits, display[14];            // frames shown and swaps accepted since boot; native_legacy_direct
    uint64_t gpu_level_ns[16], gpu_busy_ns;
    uint32_t gpu_level_mhz[16], gpu_level, gpu_changes, gpu_windows[8];
    int32_t thermal[16];                                // native_gpu_thermal, millidegrees: [2] GPU, [4] CPU, [8] cap level
    uint64_t cpu_ns, cpu_mhz_ns[3], cpu_busy_ns[3];     // busy: the busiest CPU of the cluster
    uint32_t cpu_mhz[3], cpu_throttle[9];
    uint32_t pin_gpu_mhz, pin_cpu_mhz[3];
    uint64_t pin_until_ns;
    uint32_t passes[32];                                // native_adreno_perf: [gpu passes] of the render server, of the others
    struct bench_process processes[8];                  // native_adreno_perf: [gpu proc time]
    struct bench_governor governor;                     // in force now; lease_ms: what is left, 0: the boot's settings
    uint64_t present_ns[BENCH_FRAMES], submit_ns[BENCH_FRAMES];   // frame n is at n % BENCH_FRAMES
    uint32_t jobs, reserved;                            // GPU jobs finished since boot; the ring runs them one after another
    uint64_t job_ns[BENCH_JOBS][2];                     // job n at n % BENCH_JOBS: given to the GPU, seen finished
};

static inline bool bench_pinch(const struct bench_touch *t) { return t->kind == BENCH_PINCH || t->kind == BENCH_PINCH_OLD; }
static inline bool bench_touch_valid(const struct bench_touch *t) {
    if (t->version != BENCH_VERSION) return false;
    if (t->kind == BENCH_KEY) return t->x1 > 0 && t->x1 < 16 && !(t->x1 & (t->x1 - 1)) && t->ms >= 20 && t->ms <= 1000;
    if (t->kind != BENCH_TAP && t->kind != BENCH_SWIPE && !bench_pinch(t)) return false;
    if (t->x1 < 0 || t->x1 >= BENCH_W || t->y1 < 0 || t->y1 >= BENCH_H) return false;
    if (t->kind == BENCH_SWIPE && (t->x2 < 0 || t->x2 >= BENCH_W || t->y2 < 0 || t->y2 >= BENCH_H)) return false;
    if (bench_pinch(t)) {            // both fingers stay on the panel at either end
        const int32_t most = t->x2 > t->y2 ? t->x2 : t->y2;
        if (t->x2 < 2 || t->y2 < 2 || most > BENCH_H || t->y1 - most / 2 < 0 || t->y1 + most / 2 >= BENCH_H) return false;
    }
    return t->ms >= 20 && t->ms <= BENCH_MAX_MS && t->hold_ms <= BENCH_MAX_MS;
}
static inline bool bench_pin_valid(const struct bench_pin *p) {
    if (p->version != BENCH_VERSION || p->gpu_mhz > BENCH_MAX_GPU_MHZ || p->lease_ms > BENCH_MAX_LEASE_MS) return false;
    bool any = p->gpu_mhz != 0;
    for (unsigned d = 0; d < 3; ++d) {
        if (p->cpu_mhz[d] > BENCH_MAX_CPU_MHZ) return false;
        any |= p->cpu_mhz[d] != 0;
    }
    return !any || p->lease_ms != 0;
}
static inline bool bench_governor_off(const struct bench_governor *g) {
    return !(g->boost_level | g->boost_ms | g->floor | g->ceiling | g->up | g->target | g->lease_ms);
}
static inline bool bench_governor_valid(const struct bench_governor *g) {
    if (g->version != BENCH_VERSION) return false;
    if (bench_governor_off(g)) return true;
    return g->floor >= 1 && g->floor <= g->ceiling && g->ceiling <= BENCH_MAX_GPU_LEVEL && g->boost_level <= g->ceiling && g->boost_ms <= 5000 &&
           g->up >= 50 && g->up <= 100 && g->target >= 30 && g->target <= 95 && g->lease_ms >= 1000 && g->lease_ms <= BENCH_MAX_GOVERNOR_MS;
}

// The gesture player, one step per round of the touch thread. That thread is the only writer of the touch state, so a real finger and a
// played one can never write it at the same time. The real finger wins: the played gesture ends, and its contact is gone from the next
// set the panel publishes. The finger-up belongs to the player, so it comes whatever happens to the program that asked.
struct bench_player {
    struct bench_touch t;
    uint64_t start_ns;
    bool active, down, last;
    uint32_t rest;                   // rounds of the hold so far
    bool second, parted;             // a pinch: x, y of this step's second finger are valid; it has reached its end
    int32_t second_x, second_y;
};
enum { BENCH_KEEP = 0, BENCH_CONTACT = 1, BENCH_LIFT = 2, BENCH_LOST = 3 };
static inline void bench_player_start(struct bench_player *p, const struct bench_touch *t) {
    p->t = *t;
    if (t->kind == BENCH_TAP) {p->t.x2 = t->x1; p->t.y2 = t->y1;}
    p->start_ns = 0;
    p->active = true; p->down = p->last = false;
    p->rest = 0;
    p->second = p->parted = false;
}
static inline int bench_player_step(struct bench_player *p, uint64_t now_ns, bool real_finger, int32_t *x, int32_t *y) {
    if (!p->active) return BENCH_KEEP;
    if (real_finger) {p->active = p->down = false; return BENCH_LOST;}
    if (!p->down) {p->down = true; p->start_ns = now_ns;}
    const uint64_t move = (uint64_t)p->t.ms * 1000000, all = move + (uint64_t)p->t.hold_ms * 1000000, at = now_ns - p->start_ns;
    if (p->last) {p->active = p->down = false; return BENCH_LIFT;}
    const int64_t part = (int64_t)(at < move ? at : move);
    if (bench_pinch(&p->t)) {
        const int32_t half = (p->t.x2 + (int32_t)((p->t.y2 - p->t.x2) * part / (int64_t)move)) / 2;
        *x = p->second_x = p->t.x1;
        *y = p->t.y1 - half; p->second_y = p->t.y1 + half;
        p->second = !p->parted;
        p->parted = at >= move;      // both were at the end: from the next round on the upper finger is alone, or both are gone
        p->last = at >= all;
        return BENCH_CONTACT;
    }
    *x = p->t.x1 + (int32_t)((p->t.x2 - p->t.x1) * part / (int64_t)move);
    *y = p->t.y1 + (int32_t)((p->t.y2 - p->t.y1) * part / (int64_t)move);
    p->last = at >= all;             // the end point was sent: the next round lifts the finger
    // A resting finger still sends points, a panel pixel apart. Without them iOS keeps the speed of the movement through the hold.
    if (p->t.kind == BENCH_SWIPE && at > move && !p->last && (p->rest++ & 1)) *y += *y ? -1 : 1;
    return BENCH_CONTACT;
}

#ifdef KERNEL
// Heap state (__DATA is full): one pointer, null until the touch thread's bench_start().
struct bench_kernel {
    struct bench_stats s;            // counted here: presents, submits, their rings, gpu_*, cpu_*; the rest is filled in when read
    struct bench_player player;
    struct bench_touch request;
    uint32_t state;                  // BENCH_IDLE.. the owner of `request`
    uint64_t round_ns;               // the touch thread's last round
    uint32_t pin_gpu, pin_cpu[3];
    uint64_t pin_until;
    struct bench_governor governor, boot_governor;
    uint64_t governor_until;
};
#ifdef __cplusplus
extern "C" {
#endif
extern struct bench_kernel *native_bench;
void bench_start(void);
uint64_t bench_now_ns(void);
int bench_round(bool real_finger, int32_t *x, int32_t *y);   // a pinch: the rest is in native_bench->player, the touch thread's own
void bench_frame(bool shown);
void bench_job(uint64_t submitted, uint64_t finished);   // mach_absolute_time
uint32_t bench_gpu_pin(void);
uint32_t bench_cpu_pin(unsigned domain);
bool bench_governor_held(struct bench_governor *g);
#ifdef __cplusplus
}
#endif
#endif
#endif
