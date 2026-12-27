// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GPU governor's level rules (GpuPowerProbe.cpp gpuDcvsThread), without the hardware, shared with package/live/tests/dcvs_host.cpp.
// Every time is in ticks of mach_absolute_time; a level is an index into the GMU's startup table (3 = 510, 6 = 763, 7 = 895, 8 = 960,
// 9 = 1050 MHz on the 3a's bin).
#ifndef ASTEROIDS_GPU_DCVS_H
#define ASTEROIDS_GPU_DCVS_H
#include <stdint.h>

// What can be set. The defaults are the rules as they were before these could be set.
struct GpuDcvsTune {
    unsigned boostLevel;     // a touch holds at least this level; 0: the highest one allowed (gpu-dcvs-boost-level)
    unsigned floor, ceiling; // gpu-dcvs-min, gpu-dcvs-max
    unsigned up;             // a window busier than this (%) goes straight to the highest level allowed (gpu-dcvs-up, 85)
    unsigned target;         // the busy share (%) the level is picked for (gpu-dcvs-target, 50)
    uint64_t boostAbs;       // how long a touch holds its level (gpu-dcvs-boost-ms, 1000; 0: touches do nothing)
    uint64_t restAbs;        // small jobs with pauses and no touch for this long: the idle level also while they run (gpu-rest; 0: never)
};
constexpr unsigned kGpuDcvsMinUp = 50, kGpuDcvsMinTarget = 30, kGpuDcvsMaxTarget = 95;
struct GpuDcvsState {
    unsigned cur, down, hold;
    uint64_t runNs, idleSince, touchEnd, wakeEnd;
    bool idle;
    bool rest;               // see gpuDcvsRest
    unsigned row, jobs;      // busy windows in a row; small jobs since restFrom
    uint64_t restFrom;       // the last window that was not quiet
};
struct GpuDcvsWindow {       // the 16 ms that just ended
    uint64_t t, ns, busyNs;
    bool active, touched;    // work was done; a touch report came in
};
struct GpuDcvsTimes {uint64_t idleAbs, wakeAbs;};   // 80 ms without work: the idle level; 50 ms: the boost of the first work after it
struct GpuDcvsEvents {bool touchBoost, wakeBoost, restBegan, restTouch, restWork;};   // the last two: what ended a rest

// The highest level allowed: the ceiling, less the thermal tier, which does not go below thermMin.
static inline unsigned gpuDcvsLimit(unsigned ceiling, unsigned tier, unsigned thermMin) {
    unsigned lim = ceiling > tier ? ceiling - tier : 1;
    if (tier && lim < thermMin) lim = thermMin < ceiling ? thermMin : ceiling;
    return lim;
}
template <typename MHz> unsigned gpuDcvsLevelFor(MHz &&mhz, uint64_t want, unsigned ceiling) {
    unsigned l = 1;
    while (l < ceiling && mhz(l) < want) ++l;
    return l;
}
// Any values become settings this table can run: no level above the table's `top` or `most` MHz.
template <typename MHz> void gpuDcvsFit(GpuDcvsTune &c, unsigned top, MHz &&mhz, uint64_t most) {
    const auto within = [](unsigned v, unsigned lo, unsigned hi) {return v < lo ? lo : v > hi ? hi : v;};
    c.ceiling = within(c.ceiling, 1, top);
    while (c.ceiling > 1 && mhz(c.ceiling) > most) --c.ceiling;
    c.floor = within(c.floor, 1, c.ceiling);
    if (c.boostLevel > c.ceiling) c.boostLevel = c.ceiling;
    c.up = within(c.up, kGpuDcvsMinUp, 100);
    c.target = within(c.target, kGpuDcvsMinTarget, kGpuDcvsMaxTarget);
}
// The still home screen: its clock's second hand is one small job every 100 ms. The idle level comes 80 ms after a job and the boost of the
// first work right after it, so without this the clock is high for 86 % of the time and the GPU busy for 1.4 % (seen on 2026-12-23).
// Rest: for restAbs no touch, no job that would keep the idle level's clock busy for more than kGpuRestBusy % of a window, never more than
// kGpuRestRow busy windows in a row, and at least kGpuRestJobs jobs. The first window that breaks this ends the rest.
constexpr unsigned kGpuRestBusy = 30, kGpuRestRow = 2, kGpuRestJobs = 8;
template <typename MHz> void gpuDcvsRest(const GpuDcvsTune &c, GpuDcvsState &s, const GpuDcvsWindow &w, MHz &&mhz, unsigned idleLevel, GpuDcvsEvents &e) {
    const uint64_t window = w.ns < 20000000 ? w.ns : 20000000;    // a late look does not make a long job small
    const bool small = w.busyNs * mhz(s.cur) * 100 <= window * mhz(idleLevel) * kGpuRestBusy;
    s.row = w.active ? s.row + 1 : 0;
    if (!c.restAbs || w.touched || w.t < s.touchEnd || !small || s.row > kGpuRestRow) {
        if (s.rest) (w.touched ? e.restTouch : e.restWork) = true;
        s.rest = false; s.jobs = 0; s.restFrom = w.t;
        return;
    }
    if (s.row == 1) ++s.jobs;
    if (!s.rest && s.jobs >= kGpuRestJobs && w.t - s.restFrom >= c.restAbs) s.rest = e.restBegan = true;
}
// One window. Returns the level it asks for, which may be above `lim`: the caller has the last word (a held clock, the thermal cap).
template <typename MHz> unsigned gpuDcvsStep(const GpuDcvsTune &c, GpuDcvsState &s, const GpuDcvsWindow &w, const GpuDcvsTimes &k, MHz &&mhz,
                                             unsigned lim, unsigned idleLevel, GpuDcvsEvents &e) {
    const uint64_t need = w.busyNs * mhz(s.cur) * 100 / (c.target * w.ns);
    s.runNs = w.busyNs * 100 >= w.ns * 95 ? s.runNs + w.ns : 0;
    unsigned want = s.cur;
    e.restBegan = e.restTouch = e.restWork = false;
    gpuDcvsRest(c, s, w, mhz, idleLevel, e);
    if (w.busyNs * 100 > w.ns * c.up || s.runNs >= 50000000ull) {
        want = lim;
    } else if (gpuDcvsLevelFor(mhz, need * 11 / 10, lim) > s.cur) {
        want = gpuDcvsLevelFor(mhz, need * 11 / 10, lim);
    } else if (w.active) {
        if (s.cur > c.floor && need * 10 <= mhz(s.cur - 1) * 8) {
            if (++s.down >= 4 + s.hold) want = s.cur - 1;
        } else {
            s.down = 0;
        }
    } else if (w.t - s.idleSince >= k.idleAbs) {
        want = idleLevel;
    }
    if (w.active) s.idleSince = w.t;
    if (!w.active && want == idleLevel) s.idle = true;
    e.wakeBoost = w.active && s.idle;
    if (e.wakeBoost) {s.idle = false; s.wakeEnd = w.t + k.wakeAbs;}
    e.touchBoost = false;
    if (c.boostAbs && w.touched) {
        e.touchBoost = w.t >= s.touchEnd;
        s.touchEnd = w.t + c.boostAbs;
    }
    if (w.t < s.touchEnd) {
        const unsigned boost = c.boostLevel && c.boostLevel < lim ? c.boostLevel : lim;
        if (want < boost) want = boost;
        else if (want > lim) want = lim;
    } else if (w.t < s.wakeEnd) {
        const unsigned wake = gpuDcvsLevelFor(mhz, mhz(s.cur) * 2 > 578 ? mhz(s.cur) * 2 : 578, lim);
        if (want < wake) want = wake;
    }
    // The floor holds while there is work or a boost runs; only an idle GPU goes below it.
    const unsigned low = w.active || w.t < s.wakeEnd || w.t < s.touchEnd ? c.floor : idleLevel;
    if (s.rest) {e.wakeBoost = false; return idleLevel;}
    if (e.restTouch || e.restWork) return lim;     // where the clock would mostly have been without the rest
    return want < low ? low : want;
}
#endif
