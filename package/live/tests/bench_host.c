// Host test of BenchProbe.h: the player's path, bounds, the finger-up, and that a real finger wins.
#include <stdio.h>
#include <string.h>
#include "../../BenchProbe.h"
enum { V = BENCH_VERSION };
static int failed;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

static struct bench_touch swipe(int x1, int y1, int x2, int y2, unsigned ms, unsigned hold) {
    return (struct bench_touch){BENCH_VERSION, BENCH_SWIPE, x1, y1, x2, y2, ms, hold};
}
// Plays t in rounds of `step` ns; returns the contacts sent. Checks that the path only goes forward, ends at the end point and lifts once.
static unsigned play(struct bench_touch t, uint64_t step) {
    struct bench_player p = {0};
    CHECK(bench_touch_valid(&t));
    bench_player_start(&p, &t);
    unsigned contacts = 0, lifts = 0;
    int32_t x = -1, y = -1, fx = t.kind == BENCH_TAP ? t.x1 : t.x2, fy = t.kind == BENCH_TAP ? t.y1 : t.y2;
    uint64_t now = 123456789;
    for (unsigned round = 0; round < 2000; ++round, now += step) {
        int32_t nx = x, ny = y;
        const int s = bench_player_step(&p, now, false, &nx, &ny);
        if (s == BENCH_CONTACT) {
            CHECK(!lifts);
            if (!contacts) CHECK(nx == t.x1 && ny == t.y1);
            else if (now - 123456789 <= t.ms * 1000000ull) CHECK((t.y1 <= fy ? ny >= y : ny <= y) && (t.x1 <= fx ? nx >= x : nx <= x));
            else CHECK(nx == fx && (ny == fy || (t.kind == BENCH_SWIPE && t.hold_ms && ny == fy + (fy ? -1 : 1))));
            CHECK(nx >= 0 && nx < BENCH_W && ny >= 0 && ny < BENCH_H);
            x = nx; y = ny; ++contacts;
        } else if (s == BENCH_LIFT) {
            ++lifts;
            CHECK(x == fx && y == fy);
        } else CHECK(s == BENCH_KEEP);
    }
    CHECK(lifts == 1 && !p.active && contacts >= 2);
    return contacts;
}
// The path without the tremble of a hold: what every other gesture has to send, round by round.
static int plain(const struct bench_touch *t, uint64_t at, bool *last, int32_t *x, int32_t *y) {
    const int64_t move = t->ms * 1000000ll, part = (int64_t)at < move ? (int64_t)at : move;
    const int32_t x2 = t->kind == BENCH_TAP ? t->x1 : t->x2, y2 = t->kind == BENCH_TAP ? t->y1 : t->y2;
    if (*last) return BENCH_LIFT;
    *x = t->x1 + (int32_t)((x2 - t->x1) * part / move);
    *y = t->y1 + (int32_t)((y2 - t->y1) * part / move);
    *last = (int64_t)at >= move + t->hold_ms * 1000000ll;
    return BENCH_CONTACT;
}
static uint32_t rnd(uint32_t n) {
    static uint32_t seed = 1;
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}
static void compare(void) {
    for (unsigned n = 0; n < 60000; ++n) {
        struct bench_touch t = {BENCH_VERSION, BENCH_SWIPE};
        t.x1 = rnd(BENCH_W); t.y1 = rnd(BENCH_H); t.x2 = rnd(BENCH_W); t.y2 = rnd(BENCH_H);
        t.ms = 20 + rnd(600); t.hold_ms = n % 3 ? rnd(900) : 0;
        if (n % 3 == 1) t.kind = BENCH_TAP;                  // a long press keeps still
        const bool trembles = n % 3 == 2;
        struct bench_player p = {0};
        bench_player_start(&p, &t);
        bool last = false;
        int32_t before = -1;
        unsigned same = 0;
        for (uint64_t now = 5000, at = 0; ; at += 9000000 + rnd(4000000)) {
            int32_t x = 0, y = 0, px = 0, py = 0;
            const int s = bench_player_step(&p, now + at, false, &x, &y), e = plain(&t, at, &last, &px, &py);
            if (s != e || x != px || (y != py && !(trembles && at > t.ms * 1000000ull && !last && y == py + (py ? -1 : 1)))) {
                printf("gesture %u: %d %d,%d instead of %d %d,%d\n", n, s, x, y, e, px, py); failed = 1; return;
            }
            if (s == BENCH_LIFT) break;
            if (trembles && at > t.ms * 1000000ull && !last) {   // never still for more than two rounds
                same = y == before ? same + 1 : 0;
                CHECK(same < 2);
            }
            before = y;
        }
    }
}
// Two fingers up to the end point, then the upper one alone for the hold, one finger-up at the end.
static void pinch(int from, int to, unsigned ms, unsigned hold, unsigned both, unsigned alone) {
    struct bench_touch t = {V, BENCH_PINCH, 540, 1200, from, to, ms, hold};
    struct bench_player p = {0};
    CHECK(bench_touch_valid(&t));
    bench_player_start(&p, &t);
    unsigned two = 0, one = 0, lifts = 0;
    int32_t x = 0, y = 0;
    for (unsigned round = 0; round < 500; ++round) {
        const int s = bench_player_step(&p, 77 + round * 10000000ull, false, &x, &y);
        if (s == BENCH_LIFT) ++lifts;
        if (s != BENCH_CONTACT) continue;
        CHECK(!lifts && x == 540);
        if (p.second) {
            const int d = p.second_y - y, want = from + (to - from) * (int)(round * 10 < ms ? round * 10 : ms) / (int)ms;
            CHECK(!one && p.second_x == 540 && d >= want - 2 && d <= want + 2 && y + p.second_y == 2400);
            ++two;
        } else {
            CHECK(y == 1200 - to / 2);
            ++one;
        }
    }
    if (two != both || one != alone || lifts != 1 || p.active) { printf("pinch %d to %d: %u rounds with two, %u with one, %u lifts\n", from, to, two, one, lifts); failed = 1; }
}
int main(void) {
    pinch(200, 800, 300, 100, 31, 10);
    pinch(900, 100, 250, 0, 26, 0);                              // both leave together
    pinch(200, 2380, 20, 30, 3, 3);
    compare();
    CHECK(play(swipe(540, 2388, 540, 1400, 150, 0), 10000000) == 16);
    CHECK(play(swipe(0, 0, 1079, 2391, 300, 100), 10000000) == 41);
    play(swipe(1079, 2391, 0, 0, 5000, 5000), 10700000);
    play(swipe(900, 1200, 100, 1200, 20, 0), 47000000);          // rounds slower than the whole gesture
    play((struct bench_touch){BENCH_VERSION, BENCH_TAP, 672, 1757, 9999, -5, 60, 0}, 10000000);   // a tap ignores x2, y2

    struct bench_touch bad[] = {
        swipe(-1, 0, 5, 5, 100, 0), swipe(1080, 0, 5, 5, 100, 0), swipe(0, 2392, 5, 5, 100, 0), swipe(0, 0, 1080, 5, 100, 0),
        swipe(0, 0, 5, -1, 100, 0), swipe(0, 0, 5, 5, 19, 0), swipe(0, 0, 5, 5, 5001, 0), swipe(0, 0, 5, 5, 100, 5001),
        swipe(INT32_MIN, 0, INT32_MAX, 0, UINT32_MAX, UINT32_MAX), {V + 1, BENCH_TAP, 1, 1, 0, 0, 50, 0}, {V, 0, 1, 1, 0, 0, 50, 0},
        {V, 6, 1, 1, 0, 0, 50, 0}, {V, BENCH_PINCH, 540, 1200, 1, 600, 200, 0}, {V, BENCH_PINCH, 540, 1200, 200, 2400, 200, 0},
        {V, BENCH_PINCH, 540, 200, 200, 402, 200, 0}, {V, BENCH_PINCH, 540, 2200, 600, 200, 200, 0}, {V, BENCH_PINCH, 1080, 1200, 200, 600, 200, 0},
        {V, BENCH_PINCH, 540, INT32_MIN, INT32_MAX, INT32_MAX, 200, 0}, {V, BENCH_PINCH_OLD, 540, 1200, INT32_MIN, 600, 200, 0}, {V, BENCH_KEY, 0, 0, 0, 0, 50, 0}, {V, BENCH_KEY, 16, 0, 0, 0, 50, 0}, {V, BENCH_KEY, 6, 0, 0, 0, 50, 0},
        {V, BENCH_KEY, INT32_MIN, 0, 0, 0, 50, 0}, {V, BENCH_KEY, 2, 0, 0, 0, 1001, 0}};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) if (bench_touch_valid(&bad[i])) { printf("bad[%u] accepted\n", i); failed = 1; }
    CHECK(bench_touch_valid(&(struct bench_touch){V, BENCH_KEY, BENCH_KEY_POWER, 0, 0, 0, 80, 0}));

    // A real finger in every round of a gesture, before the first contact too: the player stops at once and stays silent.
    for (unsigned at = 0; at < 18; ++at) {
        struct bench_player p = {0};
        struct bench_touch t = swipe(540, 2000, 540, 1000, 150, 0);
        int32_t x, y;
        bench_player_start(&p, &t);
        for (unsigned round = 0; round < 40; ++round) {
            const bool was = p.active;
            const int s = bench_player_step(&p, 1000000000ull + round * 10000000ull, round >= at, &x, &y);
            if (round == at) CHECK(s == (was ? BENCH_LOST : BENCH_KEEP));
            if (round > at) CHECK(s == BENCH_KEEP);
        }
        CHECK(!p.active && !p.down);
    }
    CHECK(bench_pin_valid(&(struct bench_pin){V, 1050, {0, 0, 0}, 1000}));
    CHECK(bench_pin_valid(&(struct bench_pin){V, 0, {0, 0, 0}, 0}));
    CHECK(!bench_pin_valid(&(struct bench_pin){V, 1051, {0, 0, 0}, 1000}));
    CHECK(!bench_pin_valid(&(struct bench_pin){V, 1150, {0, 0, 0}, 1000}));
    CHECK(!bench_pin_valid(&(struct bench_pin){V, 0, {0, 2000, 0}, 0}));          // no lease
    CHECK(!bench_pin_valid(&(struct bench_pin){V, 0, {0, 0, 4001}, 1000}));
    CHECK(!bench_pin_valid(&(struct bench_pin){V, 510, {0, 0, 0}, 600001}));
    CHECK(!bench_pin_valid(&(struct bench_pin){0, 510, {0, 0, 0}, 1000}));
    // boost level, boost ms, floor, ceiling, up, target, lease
    const struct bench_governor good[] = {{V, 0, 0, 0, 0, 0, 0, 0}, {V, 0, 1000, 6, 9, 85, 50, 1000}, {V, 3, 250, 3, 9, 90, 75, 7200000},
                                          {V, 9, 0, 9, 9, 100, 95, 60000}, {V, 1, 5000, 1, 1, 50, 30, 60000}};
    for (unsigned i = 0; i < sizeof good / sizeof *good; ++i) if (!bench_governor_valid(&good[i])) { printf("good[%u] refused\n", i); failed = 1; }
    const struct bench_governor wrong[] = {
        {V + 1, 0, 1000, 6, 9, 85, 50, 1000}, {0, 0, 0, 0, 0, 0, 0, 0}, {V, 0, 1000, 6, 10, 85, 50, 1000}, {V, 10, 1000, 6, 9, 85, 50, 1000}, {V, 8, 1000, 6, 7, 85, 50, 1000},
        {V, 0, 1000, 0, 9, 85, 50, 1000}, {V, 0, 1000, 8, 7, 85, 50, 1000}, {V, 0, 5001, 6, 9, 85, 50, 1000}, {V, 0, 1000, 6, 9, 49, 50, 1000}, {V, 0, 1000, 6, 9, 101, 50, 1000},
        {V, 0, 1000, 6, 9, 85, 0, 1000}, {V, 0, 1000, 6, 9, 85, 96, 1000}, {V, 0, 1000, 6, 9, 85, 50, 0}, {V, 0, 1000, 6, 9, 85, 50, 7200001},
        {V, 0, 0, 0, 0, 0, 0, 1000}, {V, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX}};
    for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; ++i) if (bench_governor_valid(&wrong[i])) { printf("wrong[%u] accepted\n", i); failed = 1; }
    printf(failed ? "bench: FAILED\n" : "bench: ok\n");
    return failed;
}
