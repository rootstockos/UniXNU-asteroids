// SPDX-License-Identifier: BSD-2-Clause-Patent
// BootResetCore.h against a software model of the power chip's bus: run.sh replaces its register pointers by Reg, which acts on a write.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
struct Reg {
    uint32_t v = 0;
    operator uint32_t() const { return v; }
    Reg &operator=(uint32_t value);
};
#include "BootResetCoreModel.h"
#include "../../BootResetLab.h"

static std::vector<Reg> core(0x3000 / 4), cnfg(0x4000 / 4), obs(0x8000 / 4), chn(0x40000 / 4);
static uint8_t cell[256];
static int writes, wrong, fail_read, fail_write, stuck;   // stuck: the cell takes no write
constexpr int kApid = 9;
Reg &Reg::operator=(uint32_t value) {
    v = value;
    if (this >= obs.data() && this < obs.data() + obs.size()) {
        const size_t at = this - obs.data();
        if (at % 8 == 0) {
            wrong += at / 8 != kApid || value >> 27 != 1 || (value & 7);
            obs[at + 6].v = cell[(value >> 4) & 0xff]; obs[at + 2].v = fail_read ? 3 : 1;
        }
    } else if (this >= chn.data() && this < chn.data() + chn.size()) {
        const size_t at = this - chn.data();
        if (at % 0x400 == 0) {
            wrong += at / 0x400 != kApid || value >> 27 != 0 || (value & 7) || ((value >> 4) & 0xff) != 0x48;
            ++writes;
            if (!fail_write && !stuck) cell[(value >> 4) & 0xff] = (uint8_t)chn[at + 4].v;
            chn[at + 2].v = fail_write ? 5 : 1;
        }
    }
    return *this;
}
static int failed;
static void check(bool ok, const char *what) { if (!ok) { ++failed; printf("boot reset: FAILED: %s\n", what); } }

int main() {
    core[0].v = 0x70010000; core[1].v = 896;                         // as the phone reports them
    for (int i = 0; i < 896; ++i) { core[0x800 + i].v = (0x300u + i) << 8; cnfg[i].v = 3; }
    core[0x800 + 4].v = 0x071 << 8;                                  // another owner's mapping of the same peripheral comes first
    core[0x800 + kApid].v = 0x071 << 8; cnfg[kApid].v = 0;
    br_arbiter a = {core.data(), cnfg.data(), 0};
    br_found f;
    check(!br_find(&a, &f) && f.apid == kApid && f.owner == 0, "the mapping this processor owns is chosen");
    uint8_t before, after;
    for (int start = 0; start < 256; ++start) {
        memset(cell, 0xa5, sizeof cell); cell[0x48] = (uint8_t)start; writes = 0;
        check(!br_set_bootloader(obs.data(), chn.data(), &a, f.apid, &before, &after) && before == start && after == cell[0x48], "written and read back");
        check(cell[0x48] >> 1 == 2 && (cell[0x48] & 1) == (start & 1) && writes == 1, "value 2, bit 0 kept, one write");
        for (int i = 0; i < 256; ++i) check(i == 0x48 || cell[i] == 0xa5, "no other byte changes");
    }
    cell[0x48] = 0; stuck = 1; check(br_set_bootloader(obs.data(), chn.data(), &a, kApid, &before, &after) == 40, "a write without effect is noticed"); stuck = 0;
    fail_write = 1; check(br_set_bootloader(obs.data(), chn.data(), &a, kApid, &before, &after) == 22, "a refused write is noticed"); fail_write = 0;
    fail_read = 1; writes = 0; check(br_set_bootloader(obs.data(), chn.data(), &a, kApid, &before, &after) == 12 && !writes, "no write when the cell cannot be read"); fail_read = 0;
    core[0].v = 0x80000000; check(br_find(&a, &f) == 1, "another bus version is refused"); core[0].v = 0x70010000;
    cnfg[kApid].v = 2; check(!br_find(&a, &f) && f.owner != 0, "a foreign owner is reported"); cnfg[kApid].v = 0;
    core[0x800 + kApid].v = core[0x800 + 4].v = 0x999 << 8; check(br_find(&a, &f) == 3, "a missing cell is refused");
    check(!wrong, "only the cell's channel and byte are used");
    // the watchdog counts as running only when every single part of it does
    check(boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 1, 0, 0, 0) && boot_reset_watchdog_runs(UINT32_MAX, 0, 2, 900, 15000, 0, 0), "a pinged watchdog runs");
    check(!boot_reset_watchdog_runs(0, 0, 1, 5, 100, 0, 0), "let go: does not run");
    check(!boot_reset_watchdog_runs(UINT32_MAX, -1, 1, 5, 100, 0, 0), "not enabled by the hypervisor: does not run");
    check(!boot_reset_watchdog_runs(UINT32_MAX, 0, 0, 5, 100, 0, 0), "no thread: does not run");
    check(!boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 0, 100, 0, 0), "never pinged: does not run");
    check(!boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 5, 15001, 0, 0) && !boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 5, UINT64_MAX, 0, 0), "an old ping: does not run");
    check(!boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 5, 100, 1, 0) && !boot_reset_watchdog_runs(UINT32_MAX, 0, 1, 5, 100, 0, 1), "held or panicked: does not run");
    if (!failed) puts("boot reset: ok");
    return failed != 0;
}
