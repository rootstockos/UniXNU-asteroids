/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* asteroids: which L3 and DDR level the CPUs ask for (MemVotes.h). No hardware access, so package/tests/mem_policy_host.c can run it. */
#ifndef ASTEROIDS_MEM_POLICY_H
#define ASTEROIDS_MEM_POLICY_H
#include <stdint.h>

enum {MemTierQuiet = 0, MemTierMid = 1, MemTierHigh = 2, MemHoldWindows = 30};

typedef struct {unsigned tier, below;} MemPolicy;

/* busy_e and busy_p: per mille of the busiest CPU of the A520 cluster and of the A720 clusters in the last 16 ms window. The tier
 * rises at once and falls after MemHoldWindows windows in a row (about half a second) that asked for less. */
static inline unsigned mem_policy_step(MemPolicy *p, int hold_high, uint32_t busy_e, uint32_t busy_p) {
    const unsigned want = hold_high || busy_p >= 500 || busy_e >= 800 ? MemTierHigh : busy_p >= 100 || busy_e >= 200 ? MemTierMid : MemTierQuiet;
    if (want >= p->tier) {p->tier = want; p->below = 0;}
    else if (++p->below >= MemHoldWindows) {p->tier = want; p->below = 0;}
    return p->tier;
}

/* The entry of an ascending table for a tier: the highest for High, the lowest at or above 2/3 (Mid) or 1/3 (Quiet) of it. */
static inline unsigned mem_policy_level(const uint32_t *khz, unsigned count, unsigned tier) {
    if (!count) return 0;
    const unsigned top = count - 1;
    if (tier >= MemTierHigh) return top;
    unsigned at = 0;
    while (at < top && (uint64_t)khz[at] * 3 < (uint64_t)khz[top] * (tier + 1)) ++at;
    return at;
}
#endif
