// Host test of ThreadCounters.h's bookkeeping against a pretended machine: eight cores with their own counters, one thread that runs,
// enters the kernel, sleeps and changes cores. What the ring says must add up to what the machine did.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../ThreadCounters.h"
static int failed;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)
static struct counts_stretch ring[COUNTS_RING];
static struct counts_core core[COUNTS_CPUS];
static uint32_t count, counter[COUNTS_CPUS][COUNTS_VALUES];
static uint32_t rnd(uint32_t n) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 20) % n; }
static void tick(unsigned cpu, uint64_t add[COUNTS_VALUES]) {
    for (unsigned i = 0; i < COUNTS_VALUES; ++i) { const uint32_t d = rnd(30000000); counter[cpu][i] += d; if (add) add[i] += d; }
}
static void fresh(void) { memset(ring, 0, sizeof ring); memset(core, 0, sizeof core); count = 0; }

// The thread moves; between its stretches every core counts for others. Counters start just below their wrap.
static void moves(unsigned stretches, bool some_missing) {
    fresh();
    for (unsigned c = 0; c < COUNTS_CPUS; ++c) for (unsigned i = 0; i < COUNTS_VALUES; ++i) counter[c][i] = UINT32_MAX - rnd(5000000);
    uint64_t want[COUNTS_CPUS][COUNTS_VALUES] = {{0}}, user[COUNTS_CPUS] = {0}, now = 1000, kernel = 77;
    unsigned cpu = 5, wraps = 0;
    for (unsigned n = 0; n < stretches; ++n) {
        const bool counted = !(some_missing && cpu < 4);
        counts_begin(&core[cpu], 9, now, counted, counter[cpu]);
        uint32_t was[COUNTS_VALUES]; memcpy(was, counter[cpu], sizeof was);
        tick(cpu, counted ? want[cpu] : NULL);
        for (unsigned i = 0; i < COUNTS_VALUES; ++i) wraps += counter[cpu][i] < was[i];
        const uint32_t d = 1 + rnd(20000); now += d; user[cpu] += d;
        CHECK(counts_end(&core[cpu], ring, &count, 9, cpu, now, kernel, counted, counter[cpu]));
        CHECK(ring[n % COUNTS_RING].kernel == kernel && ring[n % COUNTS_RING].number == n);
        const uint32_t k = rnd(500); kernel += k; now += k + rnd(3000);
        for (unsigned c = 0; c < COUNTS_CPUS; ++c) tick(c, NULL);
        if (!rnd(4)) cpu = rnd(COUNTS_CPUS);
    }
    CHECK(count == stretches && wraps > 20);
    uint64_t got[COUNTS_CPUS][COUNTS_VALUES] = {{0}}, time[COUNTS_CPUS] = {0}, last = 0;
    for (unsigned n = 0; n < count; ++n) {
        const struct counts_stretch *s = &ring[n];
        CHECK(s->cpu < COUNTS_CPUS && s->start >= last && s->counted == !(some_missing && s->cpu < 4));
        last = s->start + s->length; time[s->cpu] += s->length;
        for (unsigned i = 0; i < COUNTS_EVENTS; ++i) got[s->cpu][i] += s->events[i];
        got[s->cpu][COUNTS_EVENTS] += s->cycles;
    }
    CHECK(!memcmp(got, want, sizeof got) && !memcmp(time, user, sizeof time));
}
static void switches(void) {
    fresh();
    uint32_t v[COUNTS_VALUES] = {1, 2, 3, 4, 5, 6, 7}, w[COUNTS_VALUES] = {11, 12, 13, 14, 15, 16, 17};
    // on in the middle of a stretch: nothing was begun, so its end counts nothing
    CHECK(!counts_end(&core[4], ring, &count, 1, 4, 100, 0, true, w) && count == 0);
    // off in the middle: the end never comes; the next order must not take the old beginning
    counts_begin(&core[4], 1, 100, true, v);
    CHECK(!counts_end(&core[4], ring, &count, 2, 4, 200, 0, true, w) && count == 0);
    CHECK(!counts_end(&core[4], ring, &count, 1, 4, 200, 0, true, w) && count == 0);      // and it is gone for good
    // the same on another core than the one it goes on with
    counts_begin(&core[4], 2, 300, true, v);
    counts_begin(&core[7], 3, 400, true, v);
    CHECK(counts_end(&core[7], ring, &count, 3, 7, 450, 5, true, w) && count == 1 && ring[0].events[0] == 10 && ring[0].cycles == 10 && ring[0].length == 50);
    CHECK(!counts_end(&core[4], ring, &count, 3, 4, 500, 5, true, w) && count == 1);
    // a beginning nobody ended is replaced by the next
    counts_begin(&core[7], 3, 500, true, v); counts_begin(&core[7], 3, 600, true, w);
    CHECK(counts_end(&core[7], ring, &count, 3, 7, 610, 5, true, w) && ring[1].start == 600 && ring[1].events[0] == 0);
    // counters that went away in the middle leave the time and the core, no numbers
    counts_begin(&core[7], 3, 700, true, v);
    CHECK(counts_end(&core[7], ring, &count, 3, 7, 710, 5, false, w) && !ring[2].counted && !ring[2].cycles && !ring[2].events[3] && ring[2].length == 10);
    counts_begin(&core[7], 3, 720, false, v);
    CHECK(counts_end(&core[7], ring, &count, 3, 7, 730, 5, true, w) && !ring[3].counted && !ring[3].cycles);
    counts_begin(&core[7], 3, 1, true, v);
    CHECK(counts_end(&core[7], ring, &count, 3, 7, 1ull << 40, 5, true, w) && ring[4].length == UINT32_MAX);
}
static void full_ring(void) {
    moves(COUNTS_RING, false);
    const uint32_t before = count;
    uint32_t v[COUNTS_VALUES] = {0};
    for (unsigned n = 0; n < 100; ++n) { counts_begin(&core[1], 9, n, true, v); counts_end(&core[1], ring, &count, 9, 1, n, 0, true, v); }
    unsigned whole = 0;
    for (uint32_t n = 0; n < count; ++n) {
        const bool w = counts_whole(n, before, count, ring[n % COUNTS_RING].number);
        whole += w;
        if (n <= 100 || n >= before) CHECK(!w);
    }
    CHECK(whole == COUNTS_RING - 101);
    CHECK(counts_whole(0, 5, 5, 0) && !counts_whole(5, 5, 6, 5) && !counts_whole(3, 5, 5, 4));
}
int main(void) {
    moves(4000, false); moves(4000, true); switches(); full_ring();
    struct counts_order o = {.version = COUNTS_VERSION};
    CHECK(counts_order_valid(&o));
    o.tid = 5; CHECK(!counts_order_valid(&o));
    o.lease_ms = 60000; CHECK(!counts_order_valid(&o));
    memcpy(o.events, counts_groups[0].events, sizeof o.events); CHECK(counts_order_valid(&o));
    o.lease_ms = COUNTS_MAX_LEASE_MS + 1; CHECK(!counts_order_valid(&o));
    o.lease_ms = 1000; o.version = 2; CHECK(!counts_order_valid(&o));
    CHECK(sizeof(struct counts_stretch) == 56 && sizeof(struct counts_order) == 32);
    if (!failed) puts("thread counters, bookkeeping: ok");
    return failed;
}
