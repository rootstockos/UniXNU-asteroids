// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the CPUs' L3 and DDR votes, part of CpuFreqProbe.cpp (called on its governor thread only, cpufreq=4).
// Under Android qcom,memlat votes both from the CPU clocks; here nothing did, so the L3 stayed at the firmware's level and the DDR at the
// firmware's or the GPU's vote (547 MHz while the GPU rests at level 1).
//   L3   the EPSS L3 of the live device tree, qcom_l3_dcvs_hw: l3-base 0x17d90000 (enable 0x0, vote 0x90 = qcom,shared-offset),
//        l3tbl-base 0x17d90100, 4-byte rows as the CPU domains'. sheng's CpuFreqProbe votes the same registers.
//   DDR  the bandwidth managers SH0 (LLCC) and MC0 (DDR) through active TCS 0 of the apps RSC, which nothing else here uses (TCS 1: ADSP
//        and WPSS; TCS 2: touch, audio and Wi-Fi rails). The command words are the GPU's own bandwidth table (native_gpu_ddr_votes): the
//        quiet, mid and high tiers are its 1017, 1708 and 2092 MHz rows. DdrVote.h has the commands.
// Arguments: cpufreq-l3 and cpufreq-ddr, each 0 no vote, 1 by load (default), 2 always the highest.
// sysctl kern.ddr_perf (lab images; off at every start): the DDR's performance mode in the high tier, as Android votes it for fast cores. Its
// address and the VCDs come from the phone's command database; without them it is refused. Switching it on takes the memory timing again,
// without and with it, and stops the governor for about a quarter of a second.
// Argument preheat-min-kib=<16..512, a multiple of 16>: the least a page fault reads from a file (kernel default 32).
// Rows for the boot log, on the heap because the iOS 27 kernel's __DATA is full: [0] votes now, [1] the memory timing before and after
// the first votes, [2] the UFS link.
#ifndef ASTEROIDS_MEM_VOTES_H
#define ASTEROIDS_MEM_VOTES_H
#include <sys/errno.h>
#include "DdrVote.h"

extern "C" {
char (*native_perf_rows)[200];
// SH0 and MC0 commands of the GPU's bandwidth row `level` (GpuPowerProbe.cpp); the number of commands, 0 before the table exists.
unsigned native_gpu_ddr_votes(unsigned level, uint32_t *addresses, uint32_t *values) __attribute__((weak_import));
// ACV's address and the VCDs of SH0, MC0 and ACV; false if the command database lacks them.
bool native_gpu_ddr_acv(uint32_t *address, uint8_t *vcd) __attribute__((weak_import));
extern unsigned int preheat_min_bytes;   // osfmk/vm/vm_object.c, sysctl kern.preheat_min_bytes: the least a page fault reads from a file
int native_ufs_dme_get(uint32_t attribute, uint32_t selector, uint32_t *value) __attribute__((weak_import));
}

namespace {
constexpr uint64_t kL3Base = 0x17d90000, kRscDrv = 0x17a20000;
constexpr uint32_t kL3Enable = 0x0, kL3Table = 0x100, kL3Vote = 0x90, kRscTcs = 0xd00;
constexpr unsigned kDdrTcs = 0, kL3Rows = 40;
constexpr unsigned kDdrRow[3] = {2, 5, 6};
constexpr uint32_t kChaseLines = 32u << 20 >> 6, kNearLines = 1u << 20 >> 6;

struct MemState {
    uintptr_t l3, rsc;
    QcomRscLayout layout;
    unsigned l3Mode, ddrMode;
    unsigned l3Count;
    uint32_t l3KHz[kL3Rows];
    uint8_t l3Index[kL3Rows];
    int l3At, ddrTier;          // -1 before the first vote
    uint32_t l3First;           // the vote register as the firmware left it
    bool ddrPending;
    unsigned ddrCount, pendingTier;
    uint32_t ddrSends, ddrLate, ddrLateUp, ddrHeld;   // late: over 100 us (up: a higher tier); held: windows a higher tier had to wait
    uint32_t acvAddress, acvSent, acvPending;         // acvSent: the last value done, 0 if none since the start
    uint8_t vcd[3];
    bool acvKnown;
    uint32_t acvWanted;
    volatile uint32_t acvRequest;                     // from kern.ddr_perf, taken by the governor thread: 1 off, 2 on
    MemPolicy policy;
    volatile unsigned step;
    volatile unsigned steps;
    unsigned settle;
    uint32_t linkTries;
    uint32_t near[4], far[4], read[4];   // ns per load in 1 MiB and in 32 MiB, MB/s of a linear read
    uint32_t cpu[4], mhz[4], farAt;
    uint32_t *chase;
};
MemState *gMem;

uintptr_t mapMem(uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    return map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0;
}
uint32_t mrd(uintptr_t at) {return *reinterpret_cast<volatile uint32_t *>(at);}
void mwr(uintptr_t at, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(at) = value;
    __asm__ volatile("dsb sy" ::: "memory");
}

void l3Table(MemState &m) {
    uint32_t prev = 0;
    m.l3Count = 0;
    for (unsigned i = 0; i < kL3Rows; ++i) {
        const uint32_t row = mrd(m.l3 + kL3Table + i * 4), khz = (row >> 30) ? 19200u * (row & 0xff) : 300000u;
        if (i && khz == prev) break;
        prev = khz;
        unsigned at = m.l3Count++;
        for (; at > 0 && m.l3KHz[at - 1] > khz; --at) {m.l3KHz[at] = m.l3KHz[at - 1]; m.l3Index[at] = m.l3Index[at - 1];}
        m.l3KHz[at] = khz; m.l3Index[at] = (uint8_t)i;
    }
}
void voteL3(MemState &m, unsigned tier) {
    if (!m.l3Count) return;
    const unsigned at = mem_policy_level(m.l3KHz, m.l3Count, tier);
    if ((int)at == m.l3At) return;
    mwr(m.l3 + kL3Vote, m.l3Index[at]);
    m.l3At = (int)at;
}

// The request is done when the TCS is idle and every command has its completion bit (CMD_STATUS, 4 bytes after the data; rpmh-rsc.c).
bool ddrDone(MemState &m) {
    const uintptr_t tcs = m.rsc + kRscTcs + m.layout.tcs_stride * kDdrTcs;
    if (!(mrd(tcs + m.layout.status) & 1)) return false;
    for (unsigned c = 0; c < m.ddrCount; ++c)
        if (!(mrd(tcs + m.layout.cmd_stride * c + m.layout.cmd_data + 4) & (1u << 16))) return false;
    return true;
}
bool ddrFinish(MemState &m) {
    if (!m.ddrPending) return true;
    if (!ddrDone(m)) return false;
    QcomRpmhWrite w[4];
    const unsigned n = qcom_rpmh_finish(&m.layout, kDdrTcs, w, 4);
    for (unsigned i = 0; i < n; ++i) mwr(m.rsc + kRscTcs + w[i].offset, w[i].value);
    m.ddrPending = false; m.ddrTier = (int)m.pendingTier; ++m.ddrSends;
    if (m.acvPending) m.acvSent = m.acvPending;
    return true;
}
void voteDdr(MemState &m, unsigned tier) {
    if (!m.rsc || !&native_gpu_ddr_votes) return;
    if (!ddrFinish(m)) {if (tier > m.pendingTier) ++m.ddrHeld; return;}
    const uint32_t acv = ddr_acv(m.acvWanted, tier, m.acvSent);
    if ((int)tier == m.ddrTier && (!acv || acv == m.acvSent)) return;
    uint32_t addresses[3] = {0, 0, m.acvAddress}, values[2];
    if (native_gpu_ddr_votes(kDdrRow[tier], addresses, values) != 2) return;
    DdrRequest r;
    ddr_request(&r, addresses, values, m.vcd, acv);
    QcomRpmhWrite w[DdrWrites];
    const unsigned n = ddr_writes(&m.layout, kDdrTcs, &r, w, DdrWrites);
    if (!n) return;
    m.ddrCount = r.count; m.pendingTier = tier; m.acvPending = acv; m.ddrPending = true;
    for (unsigned i = 0; i < n; ++i) mwr(m.rsc + kRscTcs + w[i].offset, w[i].value);
    // Not before 10 us: the completion bits of the last request may still stand right after the trigger.
    uint64_t least = 0, most = 0;
    nanoseconds_to_absolutetime(10000, &least);
    nanoseconds_to_absolutetime(100000, &most);
    const uint64_t start = mach_absolute_time();
    for (uint64_t now; (now = mach_absolute_time() - start) < most;) if (now >= least && ddrFinish(m)) return;
    if ((int)tier > m.ddrTier) ++m.ddrLateUp;
    ++m.ddrLate;   // looked at again in the next window; no other vote goes out before it is done
}

// Two random cycles through a 32 MiB buffer (word 0 of each line: all of it; word 1: its first 1 MiB) and a linear read of it.
bool benchPrepare(MemState &m) {
    m.chase = static_cast<uint32_t *>(IOMallocData(kChaseLines * 64));
    if (!m.chase) return false;
    uint32_t seed = 0x2545f491;
    const uint32_t sizes[2] = {kChaseLines, kNearLines};
    for (unsigned k = 0; k < 2; ++k) {
        for (uint32_t i = 0; i < sizes[k]; ++i) m.chase[i * 16 + k] = i;
        for (uint32_t i = sizes[k] - 1; i > 0; --i) {   // Sattolo: one cycle
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            const uint32_t j = seed % i, v = m.chase[i * 16 + k];
            m.chase[i * 16 + k] = m.chase[j * 16 + k]; m.chase[j * 16 + k] = v;
        }
    }
    return true;
}
uint32_t chaseNs(const uint32_t *lines, unsigned word, uint32_t loads, uint32_t &at) {
    const uint64_t start = mach_absolute_time();
    for (uint32_t i = 0; i < loads; ++i) at = *const_cast<const volatile uint32_t *>(&lines[at * 16 + word]);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    return (uint32_t)(ns / loads);
}
// The core's clock: a chain of additions that each wait for the one before, one cycle each.
uint32_t coreMHz() {
    uint64_t x = 1, ns = 0;
    const uint64_t start = mach_absolute_time();
    for (unsigned i = 0; i < 10000; ++i)
        __asm__ volatile("add %0, %0, #1\n add %0, %0, #3\n add %0, %0, #1\n add %0, %0, #3\n add %0, %0, #1\n add %0, %0, #3\n add %0, %0, #1\n"
                         " add %0, %0, #3\n add %0, %0, #1\n add %0, %0, #3" : "+r"(x));
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    return ns ? (uint32_t)(100000ull * 1000 / ns) : 0;
}
// The far walk goes on where the last one stopped: begun again at line 0, it would find its 20000 lines (1.2 MiB) in the L3.
void bench(MemState &m, unsigned slot) {
    uint32_t near = ~0u, far = ~0u, read = 0, nearAt = 0;
    (void)chaseNs(m.chase, 1, kNearLines, nearAt);
    for (unsigned r = 0; r < 3; ++r) {
        const uint32_t a = chaseNs(m.chase, 1, kNearLines, nearAt), b = chaseNs(m.chase, 0, 20000, m.farAt);
        const uint64_t start = mach_absolute_time();
        uint64_t sum = 0;
        for (const uint64_t *p = reinterpret_cast<uint64_t *>(m.chase), *end = p + kChaseLines * 8; p < end; p += 8) {
            sum += *const_cast<const volatile uint64_t *>(p);   // one load fetches the line
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        __asm__ volatile("" :: "r"(sum));
        const uint32_t c = ns ? (uint32_t)((uint64_t)kChaseLines * 64 * 1000 / ns) : 0;
        if (a < near) near = a;
        if (b < far) far = b;
        if (c > read) read = c;
    }
    m.near[slot] = near; m.far[slot] = far; m.read[slot] = read; m.cpu[slot] = (uint32_t)cpu_number(); m.mhz[slot] = coreMHz();
}

int benchList(char *row, int at, const char *before, const uint32_t *v, unsigned count) {
    for (unsigned i = 0; i < count; ++i) at += scnprintf(row + at, 200 - at, "%s%u", i ? "/" : before, v[i]);
    return at;
}
void benchRow(MemState &m, unsigned count) {
    char *row = native_perf_rows[1];
    int at = scnprintf(row, 200, "firmware / L3 voted / DDR voted%s", count < 4 ? "" : m.acvSent & AcvPerf ? " / ACV voted" : " / ACV not done");
    at = benchList(row, at, ": 1 MiB ", m.near, count);
    at = benchList(row, at, " ns 32 MiB ", m.far, count);
    at = benchList(row, at, " ns read ", m.read, count);
    at = benchList(row, at, " MB/s cpu ", m.cpu, count);
    at = benchList(row, at, " at ", m.mhz, count);
    scnprintf(row + at, 200 - at, " MHz");
    IOLog("ASTEROIDS MEM: %s\n", row);
}

void memRow(MemState &m) {
    const int at = scnprintf(native_perf_rows[0], 200, "l3 mode=%u %u MHz of %u (rows %u, firmware index %u) | ddr mode=%u tier=%d sends=%u late=%u (up %u, held %u) pending=%u",
             m.l3Mode, m.l3At >= 0 ? m.l3KHz[m.l3At] / 1000 : 0, m.l3Count ? m.l3KHz[m.l3Count - 1] / 1000 : 0, m.l3Count, m.l3First,
             m.ddrMode, m.ddrTier, m.ddrSends, m.ddrLate, m.ddrLateUp, m.ddrHeld, m.ddrPending);
    if (m.acvWanted || m.acvSent) scnprintf(native_perf_rows[0] + at, 200 - at, " | acv wanted=%u sent=%x", m.acvWanted, m.acvSent);
}

// PA_ActiveTx/RxDataLanes, PA_TxGear, PA_RxGear, PA_HSSeries (1 = A, 2 = B), PA_PWRMode (0x11 = fast both ways), PA_MaxRxHSGear.
bool linkRow() {
    static const uint32_t attribute[7] = {0x1560, 0x1580, 0x1568, 0x1583, 0x156a, 0x1571, 0x1587};
    uint32_t v[7];
    if (!&native_ufs_dme_get) return true;
    for (unsigned i = 0; i < 7; ++i) if (!native_ufs_dme_get(attribute[i], 0, &v[i]) && v[i] == 0xffffffff) return false;
    snprintf(native_perf_rows[2], 200, "lanes tx=%u rx=%u gear tx=%u rx=%u series=%u mode=%x max gear=%u", v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
    return true;
}

void mem_votes_start() {
    if (gMem) return;
    char (*rows)[200] = static_cast<char (*)[200]>(IOMallocZeroData(3 * 200));
    MemState *m = static_cast<MemState *>(IOMallocZeroData(sizeof(MemState)));
    if (!rows || !m) return;
    m->l3Mode = m->ddrMode = 1;
    m->steps = 5;
    PE_parse_boot_argn("cpufreq-l3", &m->l3Mode, sizeof m->l3Mode);
    uint32_t preheatKiB = 0;
    if (PE_parse_boot_argn("preheat-min-kib", &preheatKiB, sizeof preheatKiB) && preheatKiB >= 16 && preheatKiB <= 512 && !(preheatKiB & 15))
        preheat_min_bytes = preheatKiB * 1024;
    PE_parse_boot_argn("cpufreq-ddr", &m->ddrMode, sizeof m->ddrMode);
    m->l3At = m->ddrTier = -1;
    m->policy.tier = MemTierHigh;
    if (m->l3Mode) m->l3 = mapMem(kL3Base, 0x1000);
    if (m->ddrMode) m->rsc = mapMem(kRscDrv, 0x10000);
    if (m->rsc) {
        m->layout = qcom_rsc_layout(mrd(m->rsc));
        // Completion is polled: this TCS must not raise the line, whose handler (AdspProbe.cpp) only knows TCS 1.
        const uint32_t enabled = mrd(m->rsc + kRscTcs);
        if (enabled & (1u << kDdrTcs)) mwr(m->rsc + kRscTcs, enabled & ~(1u << kDdrTcs));
    }
    gMem = m;
    __atomic_store_n(&native_perf_rows, rows, __ATOMIC_RELEASE);
}

// Once per governor window. The first votes wait until all CPU domains run at a voted level and the GPU's table exists, and are
// spread over windows so that the memory timing is taken as the firmware left things, after the L3 vote and after the DDR vote.
void mem_votes_window(uint64_t, bool high, uint32_t busyE, uint32_t busyP, bool domainsReady) {
    MemState *p = gMem;
    if (!p) return;
    MemState &m = *p;
    if (m.step >= m.steps && m.acvRequest) {
        if (m.acvRequest == 1) m.acvWanted = 0;
        else if (!m.acvWanted) {m.step = 5; m.steps = 9;}
        m.acvRequest = 0;
    }
    if (m.step < m.steps) {
        uint32_t a[4], v[4];
        if (!domainsReady || !&native_gpu_ddr_votes || !native_gpu_ddr_votes(kDdrRow[2], a, v)) {
            // Without a GPU table there is no DDR vote; do not hold the L3 back for ever.
            if (!domainsReady || ++m.settle < 1250) return;
        }
        switch (m.step) {
        case 0:
            if (m.l3 && (mrd(m.l3 + kL3Enable) & 1)) {m.l3First = mrd(m.l3 + kL3Vote); l3Table(m);}
            if (benchPrepare(m)) bench(m, 0);
            break;
        case 1: voteL3(m, MemTierHigh); break;
        case 2: if (m.chase) bench(m, 1); break;
        case 3:
            if (!m.ddrMode) break;
            m.acvKnown = m.rsc && &native_gpu_ddr_acv && native_gpu_ddr_acv(&m.acvAddress, m.vcd);
            if (m.acvKnown) IOLog("ASTEROIDS MEM: ACV at %x, VCD of SH0 %u MC0 %u ACV %u\n", m.acvAddress, m.vcd[0], m.vcd[1], m.vcd[2]);
            else IOLog("ASTEROIDS MEM: no ACV in the command database, DDR performance mode refused\n");
            voteDdr(m, MemTierHigh);
            break;
        case 4:
            if (m.chase) {
                bench(m, 2);
                IOFreeData(m.chase, kChaseLines * 64);
                m.chase = nullptr;
                benchRow(m, 3);
            }
            break;
        // kern.ddr_perf=1: the third column again, then the mode and the fourth.
        case 5:
            voteL3(m, MemTierHigh);
            voteDdr(m, MemTierHigh);
            if (!m.chase) benchPrepare(m);
            break;
        case 6: ddrFinish(m); if (m.chase) bench(m, 2); break;
        case 7: m.acvWanted = 1; voteDdr(m, MemTierHigh); break;
        case 8:
            ddrFinish(m);
            if (!m.chase) break;
            bench(m, 3);
            IOFreeData(m.chase, kChaseLines * 64);
            m.chase = nullptr;
            benchRow(m, 4);
            break;
        }
        m.step = m.step + 1;
        memRow(m);
        return;
    }
    const unsigned tier = mem_policy_step(&m.policy, high, busyE, busyP);
    voteL3(m, m.l3Mode >= 2 ? (unsigned)MemTierHigh : tier);
    if (m.ddrMode) voteDdr(m, m.ddrMode >= 2 ? (unsigned)MemTierHigh : tier);
    if ((m.settle++ & 127) == 0) {
        memRow(m);
        if (m.linkTries < 20 && !native_perf_rows[2][0]) {++m.linkTries; linkRow();}
    }
}
}  // namespace

#ifdef ASTEROIDS_BENCH
// kern.ddr_perf (BenchProbe.c). Waits up to 2 s until the governor has taken the timing and sent what the change needs.
extern "C" int native_ddr_perf_set(uint32_t on) {
    MemState *m = gMem;
    if (!m || m->step < m->steps) return EAGAIN;
    if (!m->acvKnown) return ENOTSUP;
    if (on > 1) return EINVAL;
    m->acvRequest = on + 1;
    for (unsigned i = 0; i < 200; ++i) {
        IOSleep(10);
        if (m->acvRequest || m->step < m->steps) continue;
        const uint32_t acv = ddr_acv(on, (unsigned)m->ddrTier, m->acvSent);
        if (!m->ddrPending && (!acv || acv == m->acvSent)) break;
    }
    return 0;
}
extern "C" int native_ddr_perf_text(char *row, size_t size) {
    const MemState *m = gMem;
    if (!m) return 0;
    return scnprintf(row, size, "%s, ACV last sent %x, DDR tier %d, requests %u, late %u%s", m->acvWanted ? "on" : "off", m->acvSent, m->ddrTier, m->ddrSends,
                     m->ddrLate, m->acvKnown ? "" : " (not available)");
}
#endif
#endif
