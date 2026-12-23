// SPDX-License-Identifier: BSD-2-Clause-Patent
// Where one thread's time goes: the core's own event counters over every stretch that thread runs app code, and the core it ran on.
// Lab images only: the kernel side (ThreadCounters.c) needs package/thread-counters.patch in UNIXNU_EXTRA_PATCHES. Without the patch
// kern.bench_counters answers ENOTSUP. Shared by the kernel, package/live/BenchTool.m and the host test. For root.
//   kern.bench_counters  write struct counts_order: count this thread for lease_ms with these events; tid 0 ends it.
//                        read: struct counts_state, the ring of stretches, then the count once more (uint32_t).
// Off (as an image starts) no counter register is touched, and a change between app and kernel costs one load and one branch.
#ifndef ASTEROIDS_THREAD_COUNTERS_H
#define ASTEROIDS_THREAD_COUNTERS_H
#include <stdbool.h>
#include <stdint.h>

#define COUNTS_VERSION 1u
#define COUNTS_EVENTS 6u                 // what an A720 and an A520 have, besides the cycle counter
#define COUNTS_VALUES (COUNTS_EVENTS + 1)
#define COUNTS_CPUS 8u
#define COUNTS_RING 8192u                // stretches; app.open has about 1000
#define COUNTS_MAX_LEASE_MS 900000u

// Six events are read together, always with the cycles (event 0x11, in its own counter). Numbers and meanings from Arm's list for the
// Cortex-A720. "Beyond the core" is Arm's "last level of cache within the PE clock domain": the L2 missed, so the L3 or the DDR answers.
// One access can wait for the TLB and for memory in the same cycle: the TLB rows and the memory rows may overlap.
struct counts_group {
    const char *name;
    uint16_t events[COUNTS_EVENTS];
    const char *names[COUNTS_EVENTS], *meanings[COUNTS_EVENTS];
};
static const struct counts_group counts_groups[] = {
    {"where", {0x23, 0x24, 0x815c, 0x8167, 0x815b, 0x4005},
     {"STALL_FRONTEND", "STALL_BACKEND", "STALL_FRONTEND_TLB", "STALL_BACKEND_TLB", "STALL_FRONTEND_MEM", "STALL_BACKEND_MEM"},
     {"cycles without work because no instruction came", "cycles without work because the core could not take one",
      "of 0x23: waiting for an instruction address's translation", "of 0x24: waiting for a data address's translation",
      "of 0x23: waiting for instructions from beyond the core", "of 0x24: waiting for data from beyond the core"}},
    {"often", {0x08, 0x35, 0x34, 0x2a, 0x8158, 0x8164},
     {"INST_RETIRED", "ITLB_WALK", "DTLB_WALK", "L3D_CACHE_REFILL", "STALL_FRONTEND_MEMBOUND", "STALL_BACKEND_MEMBOUND"},
     {"instructions finished", "page table walks for instructions", "page table walks for data", "lines that came from the DDR",
      "of 0x23: waiting for instructions from any cache, memory or translation", "of 0x24: waiting for data from any of them"}},
};
#define COUNTS_GROUPS (sizeof counts_groups / sizeof *counts_groups)

enum { COUNTS_UNTRIED, COUNTS_READY, COUNTS_ABSENT, COUNTS_REFUSED, COUNTS_BUSY, COUNTS_FEW, COUNTS_CHANGED, COUNTS_NOT_REACHED };
static inline const char *counts_status_text(uint32_t status) {
    static const char *const text[] = {"not tried", "ready", "not available: this core reports no counters",
        "not available: the system register was refused", "not available: somebody else uses the counters",
        "not available: fewer than six counters", "not usable: the settings did not stay as written", "not available: core not reached"};
    return status < sizeof text / sizeof *text ? text[status] : "unknown";
}

struct counts_order {
    uint32_t version, lease_ms;
    uint64_t tid;
    uint16_t events[COUNTS_EVENTS];
    uint32_t reserved;
};
struct counts_stretch {                  // app code without a break: from one return to the app to the next entry into the kernel
    uint64_t start, kernel;              // mach_absolute_time; all kernel time of the thread before this stretch
    uint32_t length, cycles;
    uint32_t events[COUNTS_EVENTS];
    uint16_t cpu, counted;               // counted 0: this core's counters are not available, cycles and events are 0
    uint32_t number;
};
struct counts_state {
    uint32_t version, size;              // size of this structure, without the ring
    uint64_t tid;                        // 0: off
    uint32_t count, ring;                // stretches since the order; places in the ring, stretch n is at n % ring
    uint16_t events[COUNTS_EVENTS];
    uint32_t lease_ms;                   // what is left
    uint32_t status[COUNTS_CPUS], cpu_id[COUNTS_CPUS];          // COUNTS_...; MIDR_EL1
    uint64_t found[COUNTS_CPUS][2];      // PMCR_EL0 and PMCNTENSET_EL0 before the order; put back at the end
};

static inline bool counts_order_valid(const struct counts_order *o) {
    if (o->version != COUNTS_VERSION || o->reserved) return false;
    if (!o->tid) return true;
    for (unsigned i = 0; i < COUNTS_EVENTS; ++i) if (!o->events[i]) return false;
    return o->lease_ms >= 1000 && o->lease_ms <= COUNTS_MAX_LEASE_MS;
}

// The bookkeeping. A stretch begins and ends on the same core: a thread changes cores only inside the kernel. So each core keeps its own
// beginning, and only a core's own counters are ever subtracted. The counters are 32 bits wide; a stretch is far shorter than a turn of
// them (1.7 s at 2.5 GHz, and the timer interrupt ends it before), so the unsigned difference is right across a wrap. `order` changes with
// every order: what was begun under an old one is dropped. One thread is counted, so there is one writer at a time.
struct counts_core {
    uint64_t start;
    uint32_t values[COUNTS_VALUES];
    uint32_t order;                      // 0: no stretch open
    uint32_t counted;
};
static inline void counts_begin(struct counts_core *c, uint32_t order, uint64_t now, bool counted, const uint32_t values[COUNTS_VALUES]) {
    for (unsigned i = 0; i < COUNTS_VALUES; ++i) c->values[i] = counted ? values[i] : 0;
    c->start = now; c->counted = counted; c->order = order;
}
static inline bool counts_end(struct counts_core *c, struct counts_stretch *ring, uint32_t *count, uint32_t order, unsigned cpu, uint64_t now,
                              uint64_t kernel, bool counted, const uint32_t values[COUNTS_VALUES]) {
    const uint32_t begun = c->order;
    c->order = 0;
    if (!begun || begun != order || now < c->start) return false;
    const uint32_t n = __atomic_load_n(count, __ATOMIC_RELAXED);
    struct counts_stretch *s = &ring[n % COUNTS_RING];
    counted = counted && c->counted;
    s->start = c->start; s->kernel = kernel;
    s->length = now - c->start > UINT32_MAX ? UINT32_MAX : (uint32_t)(now - c->start);
    s->cycles = counted ? values[COUNTS_EVENTS] - c->values[COUNTS_EVENTS] : 0;
    for (unsigned i = 0; i < COUNTS_EVENTS; ++i) s->events[i] = counted ? values[i] - c->values[i] : 0;
    s->cpu = (uint16_t)cpu; s->counted = counted; s->number = n;
    __atomic_store_n(count, n + 1, __ATOMIC_RELEASE);
    return true;
}
// Is stretch n whole in a copy of the ring? `before` and `after`: the count read before and after the copy. The place of the oldest one
// may have been in use for stretch `after` already.
static inline bool counts_whole(uint32_t n, uint32_t before, uint32_t after, uint32_t number) {
    return n < before && (after < COUNTS_RING || n > after - COUNTS_RING) && number == n;
}
#endif
