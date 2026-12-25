// Host test of GpuDcvs.h: with the defaults the same levels as the rules before they could be set, bounds, the touch level, the thermal cap.
#include <stdio.h>
#include <stdlib.h>
#include "../../GpuDcvs.h"
static int failed;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)

static const uint64_t table[] = {0, 264, 362, 510, 600, 688, 763, 895, 960, 1050, 1150};   // 4 and 5 are made up, the rest is the 3a's
static uint64_t gpuMHz(unsigned l) {return table[l];}
static uint64_t ticks(uint64_t ns) {return ns * 12 / 625;}                                 // 19.2 MHz, as on the phone
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {*ns = t * 625 / 12;}
static uint32_t rnd(uint32_t n) {static uint64_t x = 88172645463325252ull; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return uint32_t(x >> 16) % n;}
static const GpuDcvsTimes times = {ticks(80000000), ticks(50000000)};
static GpuDcvsTune defaults(unsigned floor, unsigned ceiling, uint64_t boostMs) {return {0, floor, ceiling, 85, 50, ticks(boostMs * 1000000), 0};}

// The rules of 683c5f1, word for word but for the names of what they read.
struct Before {
    unsigned cur, down = 0, hold = 0; uint64_t runNs = 0, idleSince, touchEnd = 0, wakeEnd = 0; bool idle = false; unsigned touch = 0, woke = 0;
    static unsigned gpuLevelFor(uint64_t mhz, unsigned ceiling) {unsigned l = 1; while (l < ceiling && gpuMHz(l) < mhz) ++l; return l;}
    unsigned step(uint64_t t, uint64_t ns, uint64_t busyNs, bool active, bool touched, unsigned lim, unsigned floor, unsigned idleLevel, uint64_t boostAbs, uint64_t wakeAbs) {
        const uint64_t need = busyNs * gpuMHz(cur) * 2 / ns;
        runNs = busyNs * 100 >= ns * 95 ? runNs + ns : 0;
        unsigned want = cur;
        if (busyNs * 100 > ns * 85 || runNs >= 50000000ull) {
            want = lim;
        } else if (gpuLevelFor(need * 11 / 10, lim) > cur) {
            want = gpuLevelFor(need * 11 / 10, lim);
        } else if (active) {
            if (cur > floor && need * 10 <= gpuMHz(cur - 1) * 8) {
                if (++down >= 4 + hold) want = cur - 1;
            } else {
                down = 0;
            }
        } else {
            uint64_t idleNs = 0;
            absolutetime_to_nanoseconds(t - idleSince, &idleNs);
            if (idleNs >= 80000000ull) want = idleLevel;
        }
        if (active) idleSince = t;
        if (!active && want == idleLevel) idle = true;
        if (active && idle) {
            idle = false; wakeEnd = t + wakeAbs; ++woke;
        }
        if (boostAbs && touched) {
            if (t >= touchEnd) ++touch;
            touchEnd = t + boostAbs;
        }
        if (t < touchEnd) want = lim;
        else if (t < wakeEnd) {
            const unsigned wake = gpuLevelFor(gpuMHz(cur) * 2 > 578 ? gpuMHz(cur) * 2 : 578, lim);
            if (want < wake) want = wake;
        }
        const unsigned low = active || t < wakeEnd || t < touchEnd ? floor : idleLevel;
        if (want < low) want = low;
        return want;
    }
};
static void same_as_before() {
    unsigned long windows = 0, seen[11] = {};
    for (unsigned run = 0; run < 400; ++run) {
        const unsigned ceiling = 1 + rnd(9), floor = 1 + rnd(ceiling), idleLevel = 1 + rnd(floor), thermMin = 1 + rnd(9);
        const uint64_t boostMs = run % 5 ? 1000 : rnd(3) * 100;
        const GpuDcvsTune c = defaults(floor, ceiling, boostMs);
        uint64_t t = ticks(100000000000ull);
        Before old; old.cur = 1 + rnd(ceiling); old.idleSince = t;
        GpuDcvsState s = {}; s.cur = old.cur; s.idleSince = t;
        unsigned touch = 0, woke = 0, load = 0, left = 0, touching = 0, tier = 0;
        for (unsigned i = 0; i < 20000; ++i, ++windows) {
            const uint64_t dt = ticks(rnd(50) ? 16000000 + rnd(1500000) : 1000000 + rnd(200000000));
            t += dt;
            uint64_t ns; absolutetime_to_nanoseconds(dt, &ns);
            if (!left--) {load = rnd(4) ? rnd(101) : 0; left = rnd(40); touching = !rnd(4);}
            if (!rnd(300)) tier = rnd(4);
            uint64_t busy = ns / 100 * load; if (load && rnd(2)) busy = busy / 100 * (70 + rnd(45)); if (busy > ns) busy = ns;
            const bool active = busy * 50 > ns || !rnd(100), touched = touching && rnd(2);
            unsigned was = ceiling > tier ? ceiling - tier : 1;                                  // the thermal cap, as before
            if (tier && was < thermMin) was = thermMin < ceiling ? thermMin : ceiling;
            const unsigned lim = gpuDcvsLimit(ceiling, tier, thermMin);
            CHECK(lim == was);
            GpuDcvsEvents e = {};
            unsigned a = old.step(t, ns, busy, active, touched, was, floor, idleLevel, c.boostAbs, times.wakeAbs);
            unsigned b = gpuDcvsStep(c, s, {t, ns, busy, active, touched}, times, gpuMHz, lim, idleLevel, e);
            touch += e.touchBoost; woke += e.wakeBoost;
            if (a != b || touch != old.touch || woke != old.woke || s.idle != old.idle || s.down != old.down || s.runNs != old.runNs) {
                printf("run %u window %u: before %u, now %u\n", run, i, a, b); failed = 1; return;
            }
            if (a > lim) a = lim;
            if (a != old.cur) {if (rnd(200)) {old.hold = s.hold = a > old.cur; old.cur = s.cur = a;} old.down = s.down = 0;}   // now and then a failed vote
            ++seen[a];
        }
    }
    for (unsigned l = 1; l <= 9; ++l) CHECK(seen[l] > 1000);
    printf("same as before in %lu windows\n", windows);
}

// `busy` % of every window at the level it runs at. Returns the level after n windows.
struct Phone {
    GpuDcvsTune c; GpuDcvsState s = {}; uint64_t t = ticks(1000000000); unsigned lim, idleLevel = 3;
    Phone(GpuDcvsTune tune, unsigned at) : c(tune), lim(tune.ceiling) {s.cur = at; s.idleSince = t;}
    unsigned run(unsigned n, uint64_t mhzUs, bool touched) {                                    // mhzUs: work per window, us x MHz
        while (n--) {
            GpuDcvsEvents e; t += ticks(16000000);
            uint64_t busy = mhzUs * 1000 / gpuMHz(s.cur); if (busy > 16000000) busy = 16000000;
            unsigned want = gpuDcvsStep(c, s, {t, 16000000, busy, busy * 50 > 16000000, touched}, times, gpuMHz, lim, idleLevel < c.floor ? idleLevel : c.floor, e);
            CHECK(want >= 1 && want <= 9);
            if (want > lim) want = lim;
            if (want != s.cur) {s.hold = want > s.cur; s.cur = want; s.down = 0;}
        }
        return s.cur;
    }
};
static void settings() {
    GpuDcvsTune c = defaults(3, 9, 250);
    c.boostLevel = 6; c.target = 75; c.up = 90;
    CHECK(Phone(defaults(6, 9, 1000), 3).run(1, 0, true) == 9);              // as before: a touch goes to the top
    CHECK(Phone(c, 3).run(1, 0, true) == 6);                                 // the touch level
    CHECK(Phone(c, 9).run(40, 1000 * 500, true) == 6);                       // light work under a finger comes down to it, not below
    CHECK(Phone(c, 6).run(2, 1050 * 15000, true) == 9);                      // load goes above it at once
    CHECK(Phone(c, 9).run(40, 1050 * 13000, true) == 9);                     // and stays there
    {Phone p(c, 6); p.lim = 4; CHECK(p.run(5, 1050 * 16000, true) == 4);}    // the thermal cap wins over touch, load and floor
    {Phone p(c, 3); p.run(1, 0, true); CHECK(p.run(14, 0, false) == 6); CHECK(p.run(8, 0, false) == 3);}   // 250 ms, then idle
    {GpuDcvsTune d = c; d.ceiling = 7; CHECK(Phone(d, 6).run(20, 1050 * 16000, true) == 7);}
    {GpuDcvsTune d = c; d.boostAbs = 0; CHECK(Phone(d, 3).run(5, 0, true) == 3);}
    for (unsigned i = 0; i < 200000; ++i) {                                  // any values: safe settings
        const uint32_t odd[] = {0, 1, 9, 10, 15, 50, 100, UINT32_MAX};
        const auto any = [&] {return rnd(2) ? odd[rnd(8)] : rnd(110);};
        GpuDcvsTune d = {any(), any(), any(), any(), any(), ticks(any()), rnd(2) ? ticks(any()) : 0};
        const unsigned top = 1 + rnd(10);
        gpuDcvsFit(d, top, gpuMHz, 1050);
        CHECK(d.floor >= 1 && d.floor <= d.ceiling && d.ceiling <= top && gpuMHz(d.ceiling) <= 1050 && d.boostLevel <= d.ceiling && d.target >= 30 && d.target <= 95 && d.up >= 50 && d.up <= 100);
        if (failed) return;
        Phone(d, d.floor).run(12, rnd(20000) * 1050ull, rnd(2));
    }
}

// Jobs as the still home screen has them, run job by job at the clock of the moment. `kcycles` per job, one every `everyUs`.
struct Screen {
    GpuDcvsTune c; GpuDcvsState s = {}; double now = 1e6, next, left = 0; unsigned lim = 7, rests = 0, byTouch = 0, byWork = 0; unsigned long same = 0; double at[11] = {}, longest = 0;
    Screen(bool rest) : next(now + 1000) {c = {6, 6, 7, 85, 75, ticks(250000000), rest ? ticks(2000000000) : 0}; s.cur = 7; s.idleSince = s.restFrom = ticks(uint64_t(now * 1000));}
    void run(double us, double kcycles, double everyUs, bool touched = false) {
        for (const double stop = now + us; now < stop;) {
            const double end = now + (touched && s.rest ? 200 : 16000 + rnd(1600));                 // a touch cuts the wait short
            double busy = 0; bool active = false;
            for (double p = now; p < end;) {
                if (left <= 0) {
                    if (!kcycles || next >= end) break;
                    if (next > p) p = next;
                    left = kcycles * 1000; next += everyUs; if (next < p) next = p;
                }
                double d = left / double(gpuMHz(s.cur)); if (d > longest) longest = d;
                if (d > end - p) d = end - p;
                busy += d; left -= d * double(gpuMHz(s.cur)); if (left < 1) left = 0;
                p += d; active = true;
            }
            GpuDcvsEvents e; const uint64_t ns = uint64_t((end - now) * 1000);
            const bool rested = s.rest;
            const GpuDcvsWindow w = {ticks(uint64_t(end * 1000)), ns, uint64_t(busy * 1000), active, touched};
            GpuDcvsTune without = c; without.restAbs = 0; GpuDcvsState old = s; GpuDcvsEvents o; old.rest = false;
            const unsigned plain = gpuDcvsStep(without, old, w, times, gpuMHz, lim, 3, o);
            unsigned want = gpuDcvsStep(c, s, w, times, gpuMHz, lim, 3, e);
            if (!rested && !s.rest) {                                                               // outside a rest nothing is different
                ++same; CHECK(want == plain && s.down == old.down && s.idle == old.idle && s.runNs == old.runNs && s.idleSince == old.idleSince);
                CHECK(s.touchEnd == old.touchEnd && s.wakeEnd == old.wakeEnd && e.touchBoost == o.touchBoost && e.wakeBoost == o.wakeBoost);
            } else if (!s.rest) CHECK(want >= plain || want == lim);                                // and the window that ends one is not lower
            rests += e.restBegan; byTouch += e.restTouch; byWork += e.restWork;
            if (rested && !s.rest) CHECK(want == lim);                                              // out of a rest straight to the top allowed
            if (s.rest) CHECK(want == 3 && !touched);
            if (want > lim) want = lim;
            at[s.cur] += end - now;
            if (want != s.cur) {s.hold = want > s.cur; s.cur = want; s.down = 0;}
            now = end;
        }
    }
    double high() {double sum = 0, up = 0; for (unsigned l = 1; l < 11; ++l) {sum += at[l]; if (l > 3) up += at[l];} for (double &x : at) x = 0; return up / sum;}
};
static void resting() {
    Screen before(false), now(true);                                          // the home screen of 2026-12-23: 1.19 M cycles every 100 ms
    before.run(60e6, 1190, 99500); const double high = before.high(); CHECK(high > 0.80 && high < 0.92 && !before.rests);
    now.run(4e6, 1190, 99500); now.high(); CHECK(now.rests == 1); now.longest = 0;
    now.run(60e6, 1190, 99500); CHECK(now.high() == 0 && now.rests == 1 && now.longest < 2400);
    now.run(1000, 1190, 99500, true); CHECK(now.byTouch == 1 && now.s.cur == 7);                    // a touch
    now.high(); now.run(1.9e6, 1190, 99500); CHECK(now.high() > 0.80 && now.rests == 1);            // and two seconds as before
    now.run(4e6, 1190, 99500); CHECK(now.rests == 2);
    now.run(17700, 9000, 1e9); now.next = now.now; now.run(36000, 9000, 16667); CHECK(now.byWork == 1 && now.s.cur == 7);   // a big job without a touch
    {Screen p(true); p.run(10e6, 1000, 8333); CHECK(!p.rests);}               // small jobs without a pause: a scroll at 120
    {Screen p(true); p.run(10e6, 1000, 16667); CHECK(!p.rests);}              // or at 60
    {Screen p(true); p.run(10e6, 0, 1); CHECK(!p.rests);                      // no jobs at all is no rest: the first work gets its boost as before
     p.next = p.now; p.run(40000, 1190, 99500); CHECK(p.s.cur == 7);}
    {Screen p(true); p.run(10e6, 4000, 99500); CHECK(!p.rests);}              // 7.8 ms at the idle level: not small
    {Screen p(true); p.run(5e6, 1190, 99500); CHECK(p.rests == 1); p.c.restAbs = 0; p.run(17000, 1190, 99500); CHECK(!p.s.rest && p.s.cur == 7);}      // switched off
    {Screen p(true); p.run(5e6, 1190, 99500); p.next = p.now; p.run(70000, 1000, 8333); CHECK(p.byWork == 1 && p.s.cur == 7);}                        // an animation of small jobs begins
    {Screen p(true); p.lim = 4; p.run(5e6, 1190, 99500); CHECK(p.rests == 1); p.run(1000, 1190, 99500, true); CHECK(p.s.cur == 4);}                   // the heat limit holds
    unsigned long same = 0, ended = 0;                                        // random days: the checks in run() hold in every window
    for (unsigned day = 0; day < 600; ++day) {
        Screen p(true); p.lim = rnd(5) ? 7 : 4;
        for (unsigned i = 0; i < 40; ++i) {
            const double k = rnd(3) ? rnd(2000) : rnd(12000), every = rnd(2) ? 8333 + rnd(9000) : 60000 + rnd(200000);
            if (rnd(3)) p.run(20000 + rnd(3000000), k, every); else p.run(1000 + rnd(300000), k, every, true);
        }
        same += p.same; ended += p.byTouch + p.byWork;
    }
    CHECK(same > 100000 && ended > 200);
    printf("rest: the still home screen above 510 MHz for %.0f %% of the time, now 0; %lu windows outside a rest as before, %lu rests ended at the top\n", high * 100, same, ended);
}
int main() {
    same_as_before();
    settings();
    resting();
    printf(failed ? "dcvs: FAILED\n" : "dcvs: ok\n");
    return failed;
}
