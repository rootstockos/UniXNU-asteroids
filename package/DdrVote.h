/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* asteroids: the words of the CPUs' DDR request (MemVotes.h). No hardware access, so package/tests/ddr_vote_host.c can run it.
 *
 * Without the performance mode (sysctl kern.ddr_perf, lab images) two commands go out, SH0 and MC0, as before.
 * With it ACV goes along. Android's CPU side votes bit 0 of it for any DDR use and bit 1, its performance mode, while the large cores run
 * above 2300 MHz (volcano.c bcm_acv: enable_mask 0x1, perf_mode_mask 0x2; device tree qcom,memlat/ddrqos). The GPU's own voter uses bit 2.
 *
 * Android's order and flags (bcm-voter.c commit_rpmh and tcs_list_gen, rpmh_write_batch): sorted by VCD, lowest first; the commit bit on
 * the last command of each VCD; the next command waits only for those; every command asks for a response.
 *          Android, both votes on                       here, two commands               here, with ACV
 *   SH0    x = average, y = peak of all CPU-side users  the GPU table's word, x = y      the same
 *   MC0    the same                                     the same, always commit          the same
 *   ACV    0x3, 0x1 without the performance mode        not sent                         the same as Android
 *   commit, wait   last of each VCD                     as the table has it, wait on all last of each VCD */
#ifndef ASTEROIDS_DDR_VOTE_H
#define ASTEROIDS_DDR_VOTE_H
#include "MemPolicy.h"
#include "QcomRpmh.h"

#define DDR_COMMIT (1u << 30)
#define DDR_VALID (1u << 29)
enum {AcvOn = 0x1, AcvPerf = 0x2};
enum {DdrCommands = 3, DdrWrites = 3 * DdrCommands + 6};

typedef struct {unsigned count; uint32_t address[DdrCommands], value[DdrCommands], wait;} DdrRequest;

/* What ACV is to carry; 0 leaves it out of the request. sent: the last value that went out, 0 if none did since the start. Never a vote
 * of 0: switched off again it goes back to bit 0 once, where Android leaves it, and is left alone from then on. */
static inline uint32_t ddr_acv(int perf, unsigned tier, uint32_t sent) {
    if (perf) return tier >= MemTierHigh ? AcvOn | AcvPerf : AcvOn;
    return sent & AcvPerf ? AcvOn : 0;
}

/* address and vcd: SH0, MC0, ACV from the command database; value: the GPU table's words for SH0 and MC0. */
static inline void ddr_request(DdrRequest *r, const uint32_t *address, const uint32_t *value, const uint8_t *vcd, uint32_t acv) {
    if (!acv) {
        r->count = 2; r->wait = 3;
        for (unsigned i = 0; i < 2; ++i) {r->address[i] = address[i]; r->value[i] = value[i];}
        return;
    }
    unsigned order[DdrCommands] = {0, 1, 2};
    for (unsigned i = 1; i < DdrCommands; ++i)
        for (unsigned j = i; j > 0 && vcd[order[j]] < vcd[order[j - 1]]; --j) {const unsigned o = order[j]; order[j] = order[j - 1]; order[j - 1] = o;}
    r->count = DdrCommands; r->wait = 0;
    for (unsigned i = 0; i < DdrCommands; ++i) {
        const unsigned b = order[i], last = i + 1 == DdrCommands || vcd[b] != vcd[order[i + 1]];
        r->address[i] = address[b];
        r->value[i] = (b == 2 ? DDR_VALID | acv : value[b] & ~DDR_COMMIT) | (last ? DDR_COMMIT : 0);
        r->wait |= last << i;
    }
}

/* The register writes of the request; 0 if they do not fit. */
static inline unsigned ddr_writes(const QcomRscLayout *l, unsigned tcs, const DdrRequest *r, QcomRpmhWrite *w, unsigned capacity) {
    const unsigned n = qcom_rpmh_active_request(l, tcs, r->address, r->value, r->count, w, capacity);
    for (unsigned i = 0; i < n; ++i) if (w[i].offset == l->tcs_stride * tcs + l->wait_for_cmpl) w[i].value = r->wait;
    return n;
}
#endif
