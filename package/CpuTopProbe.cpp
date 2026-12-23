// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: CPU time per process, for the boot log's [cpu top] rows. Every 10 s (from CpuFreqProbe's governor thread) every process's
// user + system time (xnu recount_task_times, since the process started) is read; six snapshots are kept, so the log can show both the
// time since boot and the last minute. The table lives on the heap: the iOS 27 kernel's __DATA is full (any new global array fails prelink).
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/recount.h>   // recount_task_times, struct recount_times_mach
#include <string.h>

extern "C" {
typedef struct proc *proc_t;
typedef struct task *task_t;
typedef int (*cpu_top_iterate_fn)(proc_t, void *);
void proc_iterate(unsigned int flags, cpu_top_iterate_fn callout, void *arg, cpu_top_iterate_fn filter, void *filterarg);
int proc_pid(proc_t);
const char *proc_best_name(proc_t);
task_t proc_task(proc_t);
}

namespace {
constexpr unsigned kProcs = 640, kSnaps = 6;
constexpr unsigned kAllProcList = 1u;   // PROC_ALLPROCLIST
struct Entry {
    int pid;            // 0 = free (pid 0, the kernel, is kept as -1)
    char name[20];
    uint64_t total;     // user + system, mach units, at the newest snapshot
    uint64_t snap[kSnaps];
    uint32_t seen;      // the round it was last seen in
};
struct Table {
    Entry e[kProcs];
    uint32_t round, snaps, overflow;
    uint64_t at[kSnaps];   // mach time of each snapshot (ring, index round % kSnaps)
};
Table *gTop;
uint64_t gTenSeconds;

int visit(proc_t p, void *) {
    Table *t = gTop;
    const int pid = proc_pid(p);
    task_t task = proc_task(p);
    if (!task) return 0;
    const recount_times_mach tm = recount_task_times(task);
    const uint64_t total = tm.rtm_user + tm.rtm_system;
    const int key = pid ? pid : -1;
    Entry *slot = nullptr, *freeSlot = nullptr;
    for (unsigned i = 0; i < kProcs; ++i) {
        if (t->e[i].pid == key) {slot = &t->e[i]; break;}
        if (!freeSlot && (t->e[i].pid == 0 || t->round - t->e[i].seen > kSnaps)) freeSlot = &t->e[i];
    }
    if (!slot) {
        if (!freeSlot) {++t->overflow; return 0;}
        slot = freeSlot;
        memset(slot, 0, sizeof *slot);
        slot->pid = key;
        const char *name = proc_best_name(p);
        strlcpy(slot->name, name ? name : "?", sizeof slot->name);
        for (unsigned s = 0; s < kSnaps; ++s) slot->snap[s] = total;   // new: no time in older windows
    }
    // A process is often first seen as xpcproxy, before it execs the service it was started for.
    const char *now = proc_best_name(p);
    if (now) strlcpy(slot->name, now, sizeof slot->name);
    slot->total = total;
    slot->snap[t->round % kSnaps] = total;
    slot->seen = t->round;
    return 0;   // PROC_RETURNED
}
}

extern "C" void cpu_top_sample(void) {
    if (!gTop) {
        gTop = static_cast<Table *>(IOMallocZero(sizeof(Table)));
        if (!gTop) return;
        nanoseconds_to_absolutetime(10ull * 1000000000ull, &gTenSeconds);
    }
    Table *t = gTop;
    ++t->round;
    t->at[t->round % kSnaps] = mach_absolute_time();
    proc_iterate(kAllProcList, visit, nullptr, nullptr, nullptr);
    if (t->snaps < kSnaps) ++t->snaps;
}

// Rows for the boot log: the 12 processes with the most CPU since they started, the 12 busiest over the last minute (the oldest kept
// snapshot to the newest) and the 18 busiest over the last 10 s (the previous snapshot to the newest), as a share of one CPU, then the
// last 10 s summed over every process and over those not listed. Returns the number of rows.
extern "C" unsigned cpu_top_rows(char rows[][160], unsigned max) {
    Table *t = gTop;
    if (!t || !t->round || max < 2) return 0;
    const unsigned now = t->round % kSnaps, minuteOld = t->snaps >= kSnaps ? (t->round + 1) % kSnaps : 1u % kSnaps,
                   tenOld = (t->round + kSnaps - 1) % kSnaps;
    unsigned n = 0;
    uint64_t listedTen = 0, windowNs = 0;
    for (unsigned pass = 0; pass < 3 && n < max; ++pass) {
        const unsigned old = pass == 2 ? tenOld : minuteOld;
        windowNs = 0;
        if (t->snaps > 1 && t->at[now] > t->at[old]) absolutetime_to_nanoseconds(t->at[now] - t->at[old], &windowNs);
        // Selection by repeated maximum: 12 or 18 picks over at most 640 entries.
        bool taken[kProcs] = {};
        static const char *const heads[] = {"[cpu top] CPU s since start:", "[cpu top 1min] %us window, %% of one CPU:",
                                            "[cpu top 10s] %us window, %% of one CPU:"};
        static const char *const more[] = {"[cpu top] +", "[cpu top 1min] +", "[cpu top 10s] +"};
        int used = snprintf(rows[n], 160, heads[pass], unsigned(windowNs / 1000000000ull));
        for (unsigned k = 0; k < (pass == 2 ? 18u : 12u); ++k) {
            unsigned best = kProcs;
            uint64_t bestV = 0;
            for (unsigned i = 0; i < kProcs; ++i) {
                const Entry &e = t->e[i];
                if (!e.pid || taken[i] || t->round - e.seen > 1) continue;
                const uint64_t v = pass ? (e.snap[now] > e.snap[old] ? e.snap[now] - e.snap[old] : 0) : e.total;
                if (v > bestV) {bestV = v; best = i;}
            }
            if (best == kProcs) break;
            taken[best] = true;
            if (pass == 2) listedTen += bestV;
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(bestV, &ns);
            const Entry &e = t->e[best];
            char item[48];
            if (pass) snprintf(item, sizeof item, " %.15s(%d) %u.%u%%", e.name, e.pid < 0 ? 0 : e.pid,
                               windowNs ? unsigned(ns * 100 / windowNs) : 0u, windowNs ? unsigned(ns * 1000 / windowNs % 10) : 0u);
            else snprintf(item, sizeof item, " %.15s(%d) %u.%us", e.name, e.pid < 0 ? 0 : e.pid, unsigned(ns / 1000000000ull),
                          unsigned(ns / 100000000ull % 10));
            const size_t len = strlen(item);
            if (size_t(used) + len >= 158) {   // continue on a new row
                if (++n >= max) return n;
                used = snprintf(rows[n], 160, "%s", more[pass]);
            }
            memcpy(rows[n] + used, item, len + 1);
            used += int(len);
        }
        ++n;
    }
    if (n < max && windowNs) {
        uint64_t all = 0;
        unsigned procs = 0;
        for (unsigned i = 0; i < kProcs; ++i) {
            const Entry &e = t->e[i];
            if (!e.pid || t->round - e.seen > 1) continue;
            ++procs;
            all += e.snap[now] > e.snap[tenOld] ? e.snap[now] - e.snap[tenOld] : 0;
        }
        uint64_t allNs = 0, restNs = 0;
        absolutetime_to_nanoseconds(all, &allNs);
        absolutetime_to_nanoseconds(all > listedTen ? all - listedTen : 0, &restNs);
        snprintf(rows[n++], 160, "[cpu top 10s] all %u processes %u%% of one CPU, not listed %u%%", procs, unsigned(allNs * 100 / windowNs),
                 unsigned(restNs * 100 / windowNs));
    }
    if (t->overflow && n < max) snprintf(rows[n++], 160, "[cpu top] table full: %u processes not tracked", t->overflow);
    return n;
}
