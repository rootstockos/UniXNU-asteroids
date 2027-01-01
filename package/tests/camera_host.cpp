// SPDX-License-Identifier: BSD-2-Clause-Patent
// CameraProbe.cpp and CameraHw.c against a pretended phone: clocks that only run from a source that runs, registers that stop the phone when read
// without their clock, the two regulator chips on their bit-by-bit bus beside a radio nobody may talk to, four cameras that answer when their power,
// clock and reset are right, and a receiver and a writer that put pictures through the SMMU's tables into the memory. Each case is a process of its
// own, since the driver starts once. What it cannot show: whether the real registers are where the sources say, and the PHY's analog side.
#include <cstdarg>
#include <map>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include "camera_host.h"
#include "CameraHw.h"
#include "CameraLight.h"
#include "CameraProbe.h"
#define KERNEL_CAMERA 1
#include "CameraService.h"
#include "Sm8550AppsSmmu.h"
extern "C" {
bool sm8550_apps_smmu_lock(void) {return true;}
void sm8550_apps_smmu_unlock(void) {}
volatile int32_t native_gpu_addon_stage = 1;
void thread_set_thread_name(thread_t, const char *) {}
}
static int failed;
static const char *current = "";
#define CHECK(x) do {if (!(x)) {if (++failed < 12) printf("camera: %s: FAILED line %d: %s\n", current, __LINE__, #x);}} while (0)

// ---- the case ----
static struct {
    unsigned level = 5;
    unsigned quietAfter = 0;      // the camera stops after so many frames
    bool noChip, noMove, stuckClock, noRails, gccStuck, noLock, noWide, noTele, otherId, silent, tall, smmuBusy, swapped, badVoltage, overload, noMain, quietLarge, noLens, noLensPower, noSettings, badSettings, littleMemory, longSettings, fromStart;
    unsigned lensDies = 0;        // after so many words from us
    unsigned link;         // the set of values the link of three wires works with
    double light = 1;      // of the scene
} is;
static uint64_t now_us = 1000000;
static bool railsUp;
void IOLog(const char *f, ...) {
    if (!getenv("CAMERA_LOG")) return;
    va_list a; va_start(a, f); vprintf(f, a); va_end(a);
}
void *hostAllocate(size_t n) {CHECK(n <= 16384); return calloc(1, n);}
bool PE_parse_boot_argn(const char *name, void *value, size_t) {
    if (strcmp(name, "camera") || !is.level) return false;
    *(unsigned *)value = is.level;
    return true;
}
static unsigned joined;                                // the image processor joined the clocks this many times; it has to leave before they go off
static bool beside;
static bool controllerOn();
void asteroids_icp_join(void) {CHECK(controllerOn()); ++joined; beside = true;}
void asteroids_icp_leave(void) {CHECK(!beside || controllerOn()); beside = false;}
int asteroids_icp_draw(const struct asteroids_camera_drawing *, uint64_t *) {return 7;}
extern "C" int asteroids_video_rails(uint32_t level) {CHECK(level == 256); if (is.noRails) return -60; railsUp = true; return 0;}

// ---- the windows ----
enum {Gcc, Tlmm, Cc, Cci0, Cci, Phy, Isp, Noc, Smmu, Windows};
static const struct {uint64_t base; uint32_t size;} place[Windows] = {
    {0x00100000, 0x27000}, {0x0f100000, 0x60000}, {0x0adb0000, 0x40000}, {0x0ac15000, 0x1000}, {0x0ac16000, 0x1000}, {0x0ace4000, 0x8000}, {0x0ac62000, 0x4000},
    {0x0ac19000, 0xb000}, {SM8550_APPS_SMMU_BASE, (uint32_t)SM8550_APPS_SMMU_SIZE}};
static uint8_t *window[Windows];
IODeviceMemory *IODeviceMemory::withRange(uint64_t base, uint64_t size) {
    static IODeviceMemory one[Windows];
    for (unsigned i = 0; i < Windows; ++i) if (place[i].base == base && place[i].size == size) {one[i].window.at = ::window[i]; return &one[i];}
    CHECK(!"a window of another place");
    return nullptr;
}
static uint32_t get(unsigned w, uint32_t at) {uint32_t v; memcpy(&v, window[w] + at, 4); return v;}
static void put(unsigned w, uint32_t at, uint32_t v) {memcpy(window[w] + at, &v, 4);}

// ---- the memory, and the cache before it ----
constexpr uint64_t kPhysical = 0x880000000;
static uint8_t *cpu, *dram;
static size_t memoryBytes;
static bool started;      // the tables are in the memory: from then on only the writer writes
void clean(const volatile void *start, size_t length) {
    const size_t at = (size_t)((const uint8_t *)start - cpu);
    if (at + length > memoryBytes) {CHECK(!"clean outside of the memory"); return;}
    if (started) memcpy(cpu + at, dram + at, length); else memcpy(dram + at, cpu + at, length);   // written by the device, or by us at the start
    started = true;
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(void *, IOOptionBits, size_t size, uint64_t mask) {
    CHECK(!(size & 4095) && (kPhysical | (size - 1)) <= (mask | 4095));
    if (is.littleMemory && size > 0x1000000) return nullptr;
    memoryBytes = size;
    cpu = (uint8_t *)malloc(size); dram = (uint8_t *)malloc(size);
    memset(cpu, 0x5a, size); memset(dram, 0xa5, size);
    static IOBufferMemoryDescriptor one;
    return &one;
}
void *IOBufferMemoryDescriptor::getBytesNoCopy() {return cpu;}
uint64_t IOBufferMemoryDescriptor::getPhysicalSegment(uint64_t at, IOByteCount *length, IOOptionBits) {*length = memoryBytes - at; return kPhysical + at;}
static uint8_t *seen(uint64_t va) {     // a page of the writer's address, through the tables the driver made
    constexpr uint32_t kPages = 128 * 4096;
    int bank = -1;
    for (unsigned i = 0; i < 96; ++i) {
        const uint32_t smr = get(Smmu, 0x800 + 4 * i);
        if (smr >> 31 && !((smr ^ 0x880) & 0x7fff & ~(smr >> 16 & 0x7fff))) bank = get(Smmu, 0xc00 + 4 * i) & 255;
    }
    if (bank > 0 && get(Smmu, kPages + bank * 4096) & 1 && !(va >> 32)) {
        const uint32_t cb = kPages + bank * 4096;
        uint64_t table = (get(Smmu, cb + 0x20) | (uint64_t)get(Smmu, cb + 0x24) << 32) & 0xfffffffff000;
        for (int level = 1; level < 4; ++level) {
            uint64_t d = 0;
            const uint64_t from = table + 8 * (va >> (39 - 9 * level) & 511) - kPhysical;
            if (from + 8 <= memoryBytes) memcpy(&d, dram + from, 8);
            if ((d & 3) != 3) break;
            table = d & 0xfffffffff000;
            if (level == 3 && !(d >> 7 & 1) && table - kPhysical + 4096 <= memoryBytes) return dram + (table - kPhysical);
        }
        put(Smmu, cb + 0x58, 0x402);
    }
    CHECK(bank > 0);
    return nullptr;
}

// ---- clocks ----
static bool gccOn(uint32_t at) {return get(Gcc, at) & 1 && !is.gccStuck;}
static bool controllerOn() {return gccOn(0x26004) && !(get(Gcc, 0x26000) & 1);}
static bool domainOn() {return controllerOn() && gccOn(0x26018) && gccOn(0x2601c) && railsUp && !(get(Cc, 0x25004) & 1);}
static double pll(uint32_t at) {        // MHz, 0 when it does not run
    const uint32_t mode = get(Cc, at);
    if (!(mode & 4) || get(Cc, at + 4) != 1 || (at == 0x2000 && !(mode & 2)) || is.noLock) return 0;
    return 19.2 * ((get(Cc, at + 0x10) & 0xffff) + get(Cc, at + (at == 0x2000 ? 0x28 : 0x14)) / 65536.0 * (at != 0x2000));
}
static double output(uint32_t at, unsigned bit, double divider) {return get(Cc, at) & 1 && get(Cc, at + (at == 0x2000 ? 0x14 : 0x18)) & 1u << bit ? pll(at) / divider : 0;}
static std::map<uint32_t, double> root;     // what a root clock gives, by its register
static double source(uint32_t at, unsigned s) {
    if (s == 0) return 19.2;
    if (at >= 0x18004 && at < 0x18090) return s == 4 ? output(0x2000, 0, 1) : 0;
    if (at == 0x1c004) return s == 2 ? output(0x4000, 1, 2) : 0;
    return s == 1 ? output(0, 0, 1) : s == 6 ? output(0, 1, 2) : s == 5 ? output(0, 2, 3) : 0;
}
static double rate(uint32_t at) {
    const uint32_t c = get(Cc, at + 4);
    double r = source(at, c >> 8 & 7) * 2 / ((c & 31) + 1);
    if (c >> 12 & 3) {const unsigned m = get(Cc, at + 8), n = (~get(Cc, at + 12) & 255) + m; CHECK((~get(Cc, at + 16) & 255) == n); r = r * m / n;}
    return r;
}
static bool near(double a, double b) {return a > b * 0.999 && a < b * 1.001;}
static bool branch(uint32_t at) {return domainOn() && get(Cc, at) & 1;}
static bool runs(uint32_t at, uint32_t from, double mhz) {return branch(at) && root.count(from) && near(root[from], mhz) && rate(from) > 0;}
static bool phyRuns(unsigned n) {return runs(0x19020 + n * 0x24, 0x1c05c, 300) && runs(0x1901c + n * 0x24, 0x19004 + n * 0x24, 300) && branch(0x23004);}
static bool fast() {return root.count(0x1c004) && near(root[0x1c004], 570);}
static bool reach(unsigned w, uint32_t at = 0) {         // a register that answers
    switch (w) {
    case Gcc: case Tlmm: case Smmu: return true;
    case Cc: return controllerOn();
    case Cci: return runs(0x2201c, 0x22004, 37.5) && branch(0x23004) && branch(0x25018);
    case Cci0: return runs(0x2101c, 0x21004, 37.5) && branch(0x23004) && branch(0x25018);
    case Phy: return phyRuns(at / 0x2000);
    case Noc: return branch(0x24034) && branch(0x23004);
    default: return branch(0x1c078) && (runs(0x1c01c, 0x1c004, 350) || runs(0x1c01c, 0x1c004, 570)) && runs(0x1c048, 0x1c030, fast() ? 400 : 300) && runs(0x1c074, 0x1c05c, 300);
    }
}

// ---- the regulator chips, and their bus ----
static void watchLenses();
struct Chip {bool out; uint8_t address, reg[32]; uint64_t since;};
static Chip chip[2];
int pmicGpio(unsigned gpio, bool high) {
    CHECK(gpio == 3 || gpio == 4);
    Chip &c = chip[gpio - 3];
    if (high && !c.out) {c = {true, 0x35, {}, now_us}; c.reg[0] = 0x0d; c.reg[1] = 0x03; c.reg[3] = 0x80;}   // as on the phone
    c.out = high;
    CHECK(!(chip[0].out && chip[1].out && chip[0].address == chip[1].address));     // two of one address
    return 0;
}
// ---- the lights' chip ----
static struct {uint8_t reg[256]; uint64_t since; bool gone, silent, mute, shorted; unsigned opened, gaps;} lamp;
static bool shining(unsigned i) {
    const uint8_t timer = lamp.reg[LightTimer + i];
    return lamp.reg[LightModule] & 0x80 && lamp.reg[LightOn] >> i & 1 && (!(timer & 0x80) || now_us - lamp.since < (timer & 0x7f) * 10000u);
}
static double milliamps(unsigned i) {return shining(i) ? ((lamp.reg[LightCurrent + i] & 0x7f) + 1) * (lamp.reg[LightStep] >> i & 1 ? 5 : 12.5) : 0;}
int Pmic::open(uint32_t peripheral) {CHECK(peripheral == 0x1ee); ++lamp.opened; return lamp.gone ? -ENXIO : 0;}
int Pmic::read(uint8_t at, uint8_t *value) {
    CHECK(at == LightType || at == LightType + 1 || at == LightFaults || at == LightState);
    lamp.reg[LightFaults] = lamp.shorted && milliamps(3) > 0 ? 1 << 6 : 0;
    *value = lamp.reg[at];
    return lamp.silent || lamp.mute ? -EIO : 0;
}
int Pmic::write(uint8_t at, uint8_t value) {
    const bool was = shining(0);
    if (lamp.silent) return -EIO;
    CHECK((at >= LightTimer && at < LightModule + 1) || (at >= LightStep && at <= LightOn) || (at == LightClamp && value == 29));
    lamp.reg[at] = value;
    if (at == LightOn || at == LightModule) lamp.since = now_us;
    CHECK(!(lamp.reg[LightOn] & 6));                                    // nothing is connected there
    for (unsigned i = 0; i < 4; i += 3) CHECK(milliamps(i) <= (lamp.reg[LightTimer + i] & 0x80 ? 600 : 150));
    if (was && !shining(0)) ++lamp.gaps;
    return 0;
}
static double volts(unsigned c, unsigned output) {
    if (!chip[c].out || !(chip[c].reg[3] & 0x80) || !(chip[c].reg[3] >> (output - 1) & 1)) return 0;
    const int code = chip[c].reg[3 + output];
    return output <= 2 ? 496 + (code - 61) * 8 : 1372 + (code - 1) * 8;
}
static bool driven(unsigned gpio) {     // pulled low by us
    const uint32_t c = get(Tlmm, gpio * 0x1000);
    CHECK((c >> 2 & 15) == 0);
    return c >> 9 & 1 && !(get(Tlmm, gpio * 0x1000 + 4) & 2);
}
static struct {bool data = true, clock = true, slaveLow, active, reading; unsigned bits, byte, count, at; Chip *to;} wire;
static void busEdge() {
    const bool clock = !driven(33) && !is.stuckClock, sent = !driven(32), line = sent && !wire.slaveLow;
    if (wire.clock && clock && wire.data && !line) {wire.active = true; wire.bits = wire.byte = wire.count = 0; wire.reading = false; wire.slaveLow = false; wire.to = nullptr;}
    else if (wire.clock && clock && !wire.data && line) {wire.active = false; wire.slaveLow = false;}
    else if (wire.active && !wire.clock && clock) {
        if (wire.bits < 8) wire.byte = (wire.byte << 1 | line) & 255;
        else if (wire.reading && line) wire.active = false;      // no more wanted
        ++wire.bits;
    } else if (wire.active && wire.clock && !clock) {
        wire.slaveLow = false;
        if (wire.bits == 8) {
            if (!wire.count) {
                const unsigned address = wire.byte >> 1;
                CHECK(address == 0x35 || address == 0x61);       // the radio, the light and others are not ours
                for (Chip &c : chip) if (c.out && c.address == address && now_us - c.since >= 10000 && !(is.noChip && &c == &chip[1])) wire.to = &c;
                wire.slaveLow = wire.to;
            } else if (wire.to && !wire.reading) {
                wire.slaveLow = true;
                if (wire.count == 1) wire.at = wire.byte;
                else {
                    CHECK(wire.at < 32);
                    if (wire.at == 0x12) {CHECK(wire.byte == 2); if (!is.noMove) wire.to->address = 0x61;}
                    else {
                        CHECK(wire.at == 3 || (wire.at >= 4 && wire.at <= 10));
                        wire.to->reg[wire.at & 31] = is.badVoltage && wire.at > 3 ? 0xff : is.overload && wire.at == 3 ? 0x80 : is.noLensPower && wire.at == 3 ? (uint8_t)(wire.byte & ~0x10) : (uint8_t)wire.byte;
                        watchLenses();
                    }
                    ++wire.at;
                }
            }
        } else if (wire.bits == 9) {
            if (!wire.count) wire.reading = wire.byte & 1;
            ++wire.count;
            wire.bits = wire.byte = 0;
        }
        if (wire.reading && wire.to && wire.count && wire.bits < 8) wire.slaveLow = !(wire.to->reg[(wire.at + wire.count - 1) & 31] >> (7 - wire.bits) & 1);
    }
    wire.clock = clock;
    wire.data = sent && !wire.slaveLow;
}

// ---- the cameras ----
struct Sensor {uint8_t address; std::map<unsigned, uint8_t> reg; uint64_t since; bool alive; unsigned written; uint64_t set; bool mute; unsigned lit;};
static Sensor sensor[Cameras];
static const struct {
    uint8_t address, engine, bus, clockPin, clock, resetPin; uint16_t id;
    struct {uint8_t chip, output; uint16_t mv;} rail[4];
    struct {uint8_t chip, output; uint16_t mv;} motor;
    unsigned width, height; double line_us; unsigned lines; bool trios, red2; uint8_t settle; uint32_t rx;
} kind[Cameras] = {
    {0x1a, 1, 1, 86, 3, 43, 0x0355, {{1, 4, 2700}, {0, 4, 1804}, {1, 2, 1200}, {}}, {}, 1600, 1200, 6.4, 5224, false, false, 0x16, 3 | 0x3210 << 4 | 4 << 20},
    {0x2d, 1, 0, 85, 2, 42, 0x38e5, {{0, 4, 1804}, {1, 1, 1000}, {1, 3, 2204}, {}}, {1, 5, 2804}, 4096, 3072, 6.872, 4844, true, false, 23, 2 | 0x210 << 4 | 3 << 20 | 1 << 24},
    {0x10, 0, 0, 83, 0, 40, 0x08e9, {{0, 4, 1804}, {0, 1, 1048}, {0, 3, 2804}, {0, 6, 3004}}, {0, 5, 3100}, 4080, 3072, 5.093, 6528, true, false, 26, 2 | 0x210 << 4 | 1 << 20 | 1 << 24},
    {0x3d, 0, 1, 84, 1, 41, 0x4841, {{0, 4, 1804}, {0, 2, 1056}, {0, 7, 2804}, {}}, {}, 3280, 2464, 6.478, 5142, false, false, 20, 3 | 0x3210 << 4 | 2 << 20},
};
static unsigned word(const Sensor &s, unsigned at) {auto f = [&](unsigned a) {auto i = s.reg.find(a); return i == s.reg.end() ? 0u : i->second;}; return f(at) << 8 | f(at + 1);}
static bool powered(unsigned which) {
    const auto &k = kind[which];
    bool power = true, only = true;
    for (unsigned c = 0; c < 2; ++c) for (unsigned o = 1; o <= 7; ++o) {
        double want = 0;
        for (auto &r : k.rail) if (r.mv && r.chip == c && r.output == o) want = r.mv;
        if (want && volts(c, o) != want) power = false;
        if (k.motor.mv && k.motor.chip == c && k.motor.output == o) {CHECK(!volts(c, o) || volts(c, o) == k.motor.mv); continue;}
        // More only when it belongs to another camera that is on.
        if (!want && volts(c, o)) {
            bool others = false;
            for (auto &other : kind) if (&other != &k) {
                for (auto &r : other.rail) if (r.mv && r.chip == c && r.output == o && volts(c, o) == r.mv) others = true;
                if (other.motor.mv && other.motor.chip == c && other.motor.output == o && volts(c, o) == other.motor.mv) others = true;
            }
            if (!others || is.level != 6) only = false;
        }
    }
    const uint32_t c = get(Tlmm, k.resetPin * 0x1000u);
    const bool released = c >> 9 & 1 && get(Tlmm, k.resetPin * 0x1000u + 4) & 2;
    CHECK(!released || power);
    CHECK(!released || only);
    const bool clock = (get(Tlmm, k.clockPin * 0x1000u) >> 2 & 15) == 1 && runs(0x1801c + k.clock * 0x20, 0x18004 + k.clock * 0x20, 19.2);
    return power && released && clock;
}
// The lenses' motors: what they need before the first move, never more than a step at once, and at rest before the power goes.
struct Lens {bool on; uint64_t since; unsigned words, at, moves, least, most;};
static Lens lens[Cameras];
static void watchLenses() {
    for (unsigned i = 0; i < Cameras; ++i) if (kind[i].motor.mv) {
        const bool on = volts(kind[i].motor.chip, kind[i].motor.output) == kind[i].motor.mv;
        if (on && !lens[i].on) {CHECK(sensor[i].alive); lens[i] = {true, now_us, 0, 512, 0, 512, 512};}
        if (!on && lens[i].on) CHECK(sensor[i].alive && (lens[i].at == 512 || is.lensDies));
        lens[i].on = on;
    }
}
static bool toLens(unsigned which, const uint8_t *b, unsigned n) {
    static const uint8_t first[3][2] = {{2, 2}, {6, 0x40}, {7, 0x62}};
    Lens &l = lens[which];
    CHECK(kind[which].motor.mv && l.on && now_us - l.since >= 2000);
    if (is.noLens || (is.lensDies && l.words >= is.lensDies)) return false;
    if (l.words < 3) CHECK(n == 2 && b[0] == first[l.words][0] && b[1] == first[l.words][1]);
    else {
        const unsigned to = n == 3 ? b[1] << 8 | b[2] : 9999;
        CHECK(n == 3 && b[0] == 3 && to <= 1023 && std::abs((int)to - (int)l.at) <= 128);
        if (l.words == 3) CHECK(to == 512);
        l.at = to;
        l.least = std::min(l.least, to);
        l.most = std::max(l.most, to);
        ++l.moves;
    }
    ++l.words;
    return true;
}
static void watchCameras() {
    for (unsigned i = 0; i < Cameras; ++i) {
        const bool on = controllerOn() && powered(i);
        if (on && !sensor[i].alive) {
            sensor[i] = {kind[i].address, {}, now_us, true, 0, 0, false, 0};
            if (i) sensor[i].reg = {{0, (uint8_t)(kind[i].id >> 8)}, {1, (uint8_t)kind[i].id}}; else sensor[i].reg = {{0x16, (uint8_t)(is.otherId ? 0x05 : 0x03)}, {0x17, 0x55}};
        }
        sensor[i].alive = on;
    }
}
static void pass(uint64_t us);
struct Engine {std::vector<uint32_t> queue[2][2], answer[2]; unsigned at[2];};
static Engine engine[2];
static void cciStart(unsigned e, uint32_t v) {
    const unsigned Cci = e ? ::Cci : Cci0;
    auto &queue = engine[e].queue;
    auto &answer = engine[e].answer;
    unsigned (&at)[2] = engine[e].at;
    for (unsigned m = 0; m < 2; ++m) for (unsigned q = 0; q < 2; ++q) if (v >> (m * 2 + q) & 1) {
        auto w = queue[m][q];
        queue[m][q].clear();
        CHECK(get(Cci, 0x300 + 0x200 * m + 0x100 * q) == w.size() && w.size() >= 2 && (w[0] & 15) == 1);
        for (unsigned g = 88 + 4 * e + 2 * m; g < 90 + 4 * e + 2 * m; ++g) CHECK((get(Tlmm, g * 0x1000) & 0x203f) == (1 << 13 | 1 << 2 | 3));
        const uint8_t to = w[0] >> 4 & 127;
        CHECK(to < 0x50 || to > 0x57);                             // the EEPROMs
        unsigned which = 0;
        while (kind[which].engine != e || kind[which].bus != m) ++which;
        CHECK(to == kind[which].address || (to == 0x0c && !q));
        Sensor &s = sensor[which];
        const bool here = s.alive && now_us - s.since > 10000 && !(which == CameraUltrawide ? is.noWide : which == CameraTele ? is.noTele : which == CameraMain && is.noMain);
        if (!here) {put(Cci, 0xc0c, 1u << (27 + 2 * m + q)); continue;}
        if (q) {
            const unsigned n = w[1] >> 4;
            CHECK((w[1] & 15) == 10);
            std::vector<uint8_t> b = {0};
            for (unsigned i = 0; i < n; ++i) b.push_back(s.reg.count(at[m] + i) ? s.reg[at[m] + i] : 0);
            while (b.size() % 4) b.push_back(0);
            for (size_t i = 0; i < b.size(); i += 4) answer[m].push_back(b[i] | b[i + 1] << 8 | b[i + 2] << 16 | (uint32_t)b[i + 3] << 24);
            put(Cci, 0xc0c, 1u << (12 * m));
        } else {
            std::vector<uint8_t> b;
            for (size_t i = 1; i < w.size() - 1; ++i) for (unsigned k = 0; k < 4; ++k) b.push_back((uint8_t)(w[i] >> 8 * k));
            const unsigned n = b[0] >> 4;
            CHECK((b[0] & 15) == 9 && n >= 2 && n + 1 <= b.size() && w.back() == 0x108);
            if (to == 0x0c) {put(Cci, 0xc0c, toLens(which, &b[1], n) ? 1u << (12 * m + 4) : 1u << (27 + 2 * m)); continue;}
            at[m] = b[1] << 8 | b[2];
            static uint64_t before;                              // the pause of the pretended settings
            if (n > 2) ++s.written;
            if (which && n > 2 && at[m] == 0x5000) before = now_us;
            if (which && n > 2 && at[m] == 0x5002) CHECK(now_us - before >= 8000);
            for (unsigned i = 3; i <= n; ++i) s.reg[at[m] + i - 3] = b[i];
            pass((n + 1) * 23 + 20);                              // nine bits a byte at 400 kHz, and the asking
            if (which && at[m] >= 0x5000) s.set = now_us;
            if (at[m] == 0x100 && b[3]) s.lit = word(s, 0x202);
            if (which && at[m] == 0x100 && b[3]) {
                if (is.longSettings) for (unsigned i = 0; i < 3001; ++i) CHECK(word(s, 0x6000 + 2 * i) == (uint16_t)(i * 7 + which));
                s.mute = is.fromStart && now_us - s.set > 100000;
            }
            if (which && at[m] == 0x100 && b[3]) for (unsigned i = 0; i < 19; ++i) CHECK(word(s, 0x5000 + 2 * i) == 0x1230u + i);  // all of them, before the start
            put(Cci, 0xc0c, 1u << (12 * m + 4));
        }
    }
}

// ---- pictures ----
static uint32_t latched, latchedPending;    // the writer's address: taken over with a frame's start after "update"
static bool resumed;
static unsigned frame, written;
static uint64_t nextFrame;
static bool store(uint64_t to, const uint8_t *from, size_t bytes) {
    for (size_t i = 0; i < bytes;) {
        const size_t part = std::min(bytes - i, (size_t)(4096 - (to + i) % 4096));
        uint8_t *page = seen(to + i);
        if (!page) return false;                                   // stopped by the SMMU: no end of the frame
        memcpy(page + (to + i) % 4096, from + i, part);
        i += part;
    }
    return true;
}
// A frame of one of the large sensors: which one it was, and its number, all over. The lines are filled up to 16 bytes.
static void takeLarge(unsigned which) {
    Sensor &s = sensor[which];
    const auto &k = kind[which];
    if (is.quietLarge || s.mute) return;
    CHECK(word(s, 0x202) + 12 <= k.lines && word(s, 0x202) >= 4 && word(s, 0x204) >= 32 && word(s, 0x204) <= 512);
    const uint32_t phy = which == CameraTele ? 0x4000 : which == CameraMain ? 0 : 0x2000;
    if (!reach(Phy, phy)) {CHECK(!"no PHY"); return;}
    if (k.trios) CHECK(get(Phy, phy + 0x1014) == 0x2a && get(Phy, phy + 0x1000) == 0xe && get(Phy, phy + 0x20c) == k.settle && get(Phy, phy + 0xa0c) == k.settle && get(Phy, phy + 0xb10) == 0x35);
    else CHECK(get(Phy, phy + 0x1014) == 0xd5 && get(Phy, phy + 0x1000) == 2 && get(Phy, phy + 8) == k.settle && get(Phy, phy + 0xe08) == k.settle);
    static const uint8_t sets[3][3] = {{0xf1, 0x05, 0x37}, {0xf1, 0x3d, 0x30}, {0x41, 0x3f, 0x37}};
    if (k.trios && (get(Phy, phy + 0x268) != sets[is.link][0] || get(Phy, phy + 0x66c) != sets[is.link][1] || get(Phy, phy + 0xa8c) != sets[is.link][2])) return;
    CHECK(fast() && get(Isp, 0x100) == k.rx);
    if (!(get(Isp, 0x300) >> 31) || !resumed || !(get(Isp, 0x3900) & 1) || !latchedPending) return;
    latched = latchedPending;
    latchedPending = 0;
    const unsigned line = (k.width / 4 * 5 + 15) & ~15u;
    CHECK(get(Isp, 0x3908) == line * k.height);
    static std::vector<uint8_t> whole;
    whole.assign((size_t)line * k.height, (uint8_t)(which << 6 | (++frame & 63)));
    if (!store(latched, whole.data(), whole.size())) return;
    ++written;
    put(Isp, 0x40, get(Isp, 0x40) | (1u << 12 | 1u << 9));
    put(Isp, 0x378, k.height << 16 | k.width);
    put(Isp, 0x3028, get(Isp, 0x3028) | 1u << 13);
}
static void takeFrame() {
    unsigned which = 0;
    while (which < Cameras && !(sensor[which].alive && sensor[which].reg[0x100])) ++which;
    for (unsigned i = which + 1; i < Cameras; ++i) CHECK(!(sensor[i].alive && sensor[i].reg[0x100]));      // one sends, the others wait
    if (which == Cameras) return;
    if (which) {takeLarge(which); return;}
    Sensor &s = sensor[0];
    if (!s.alive || !s.reg[0x100] || is.silent || (is.quietAfter && frame >= is.quietAfter)) return;
    CHECK((s.reg[0x112] == 10 && s.reg[0x113] == 10) && s.reg[0x114] == 3 && word(s, 0x136) == 0x1333 && s.reg[0x901] == 0x22);
    CHECK(word(s, 0x348) - word(s, 0x344) + 1 == 2 * word(s, 0x34c) && word(s, 0x34a) - word(s, 0x346) + 1 == 2 * word(s, 0x34e));
    CHECK(word(s, 0x348) < 3280 && word(s, 0x34a) < 2464 && !(word(s, 0x344) & 1) && !(word(s, 0x346) & 1));
    CHECK(near(19.2 / s.reg[0x30d] * word(s, 0x30e) / 2, 360) && word(s, 0x820) == 2880);
    CHECK(word(s, 0x202) + 10 <= word(s, 0x340) && word(s, 0x204) <= 960);
    if (!reach(Phy, 0x6000) || get(Phy, 0x7014) != 0xd5 || get(Phy, 0x7000) != 2 || get(Phy, 0x6008) != 0x16 || get(Phy, 0x6e08) != 0x16) {CHECK(!"no PHY"); return;}
    const uint32_t rx = get(Isp, 0x100), path = get(Isp, 0x300);
    CHECK(rx == (3 | 0x3210 << 4 | 4 << 20) && (path >> 16 & 0x3f) == 0x2b && (path >> 12 & 15) == 15);
    if (!(path >> 31) || !resumed || !(get(Isp, 0x3900) & 1) || !latchedPending) return;
    latched = latchedPending;
    latchedPending = 0;           // one frame for each address, as on the phone
    const unsigned width = word(s, 0x34c), height = word(s, 0x34e) + (is.tall ? 16 : 0), pattern = word(s, 0x600);
    const double exposure = word(s, 0x202) * 1024.0 / (1024 - word(s, 0x204)) / 1000 * is.light;
    static std::vector<uint8_t> whole;
    static double made[3] = {-1, -1, -1};
    const size_t bytes = width / 4 * 5;
    const bool same = made[0] == pattern && made[1] == (pattern == 2 ? 0 : exposure) && made[2] == height;
    made[0] = pattern; made[1] = pattern == 2 ? 0 : exposure; made[2] = height;
    whole.resize(bytes * height);
    ++frame;
    CHECK(get(Isp, 0x3918) == 0 && get(Isp, 0x3908) == bytes * word(s, 0x34e) && !(latched & 15));
    for (unsigned y = 0; y < height; ++y) {
        uint8_t *line = &whole[y * bytes];
        for (unsigned x = 0; x < width && !same; ++x) {
            double c[3];
            if (pattern == 2) {
                static const uint8_t bars[8] = {7, 3, 6, 2, 5, 1, 4, 0};       // red 1, green 2, blue 4
                for (unsigned i = 0; i < 3; ++i) c[i] = bars[(x + 20) / 205] >> (is.swapped ? 2 - i : i) & 1 ? 1023 : 64;
            } else {
                const double dx = (x - 800.0) / 300, dy = (y - 600.0) / 300, sun = dx * dx + dy * dy < 1;
                c[0] = 64 + exposure * (sun ? 500 : 60 + 60 * x / 1600.0);
                c[1] = 64 + exposure * (sun ? 400 : 80 + 200 * y / 1200.0);
                c[2] = 64 + exposure * (sun ? 60 : 300 - 200 * y / 1200.0);
            }
            const unsigned colour = (x & 1) + (y & 1), v = c[colour] > 1023 ? 1023 : (unsigned)c[colour];
            uint8_t *p = &line[x / 4 * 5];
            p[x % 4] = (uint8_t)(v >> 2);
            p[4] = (uint8_t)((p[4] & ~(3 << x % 4 * 2)) | (v & 3) << x % 4 * 2);
        }
        if (!y && is.level == 6) line[0] = (uint8_t)frame;
        if (!store(latched + (uint64_t)y * bytes, line, bytes)) return;
    }
    ++written;
    put(Isp, 0x40, get(Isp, 0x40) | (1u << 12 | 1u << 9));
    put(Isp, 0x378, height << 16 | width);
    put(Isp, 0x160, get(Isp, 0x160) + height + 2);
    put(Isp, 0x3028, get(Isp, 0x3028) | 1u << 13);
}
static void pass(uint64_t us) {
    now_us += us;
    if (now_us >= nextFrame) {nextFrame = now_us + 33000; takeFrame();}
}
void IOSleep(unsigned ms) {pass(ms * 1000ull);}
void IODelay(unsigned us) {pass(us);}

// ---- a register, read or written ----
static unsigned find(const volatile uint8_t *at, uint32_t *offset) {
    for (unsigned w = 0; w < Windows; ++w) if (at >= window[w] && at < window[w] + place[w].size) {*offset = (uint32_t)(at - window[w]); return w;}
    printf("camera: %s: a register of nobody\n", current);
    exit(1);
}
static bool written_any;      // for camera=1: nothing may be
uint32_t load32(const volatile uint8_t *p) {
    uint32_t at;
    const unsigned w = find(p, &at);
    if (!reach(w, at)) {printf("camera: %s: the phone stops: window %u register %x read without its clock\n", current, w, at); exit(1);}
    uint32_t v = get(w, at);
    if (w == Gcc && at >= 0x26004 && at <= 0x2601c) v = (v & 0x7fffffff) | (gccOn(at) && at != 0x26010 && at != 0x26014 ? 0 : 1u << 31);   // those two never say so
    else if (w == Cc) {
        if (at == 0x25008) v = domainOn() ? 1u << 16 : 1u << 15;
        else if (at == 0 || at == 0x2000 || at == 0x4000) v = (v & 0x7fffffff) | (pll(at) > 0 ? 1u << 31 : 0);
        else if (at >= 0x18000 && (v & 0x7fffffff) == (v & 3) && (at & 0xfff) != 4) v = (v & 0x7fffffff) | (domainOn() && v & 1 ? 0 : (root.count(at) ? 0 : 1u << 31));
    } else if (w == Tlmm && at % 0x1000 == 4) {
        const unsigned gpio = at / 0x1000;
        const bool level = gpio == 32 ? !driven(32) && !wire.slaveLow : gpio == 33 ? !driven(33) && !is.stuckClock : (v >> 1 & 1);
        v = (v & ~1u) | level;
    } else if (w == Cci || w == Cci0) {
        auto &queue = engine[w == Cci].queue;
        auto &answer = engine[w == Cci].answer;
        for (unsigned m = 0; m < 2; ++m) {
            if (at == 0x11c + 0x100 * m) v = (uint32_t)answer[m].size();
            if (at == 0x118 + 0x100 * m && !answer[m].empty()) {v = answer[m][0]; answer[m].erase(answer[m].begin());}
            for (unsigned q = 0; q < 2; ++q) if (at == 0x304 + 0x200 * m + 0x100 * q) v = (uint32_t)queue[m][q].size();
        }
    } else if (w == Isp) {
        if (at == 0x70 || at == 0x184c) v &= get(Isp, at == 0x70 ? 0x74 : 0x1834);
    }
    return v;
}
uint64_t load64(const volatile uint8_t *p) {uint32_t at; const unsigned w = find(p, &at); return get(w, at) | (uint64_t)get(w, at + 4) << 32;}
void store64(volatile uint8_t *p, uint64_t v) {uint32_t at; const unsigned w = find(p, &at); CHECK(w == Smmu); memcpy(window[w] + at, &v, 8);}
void store32(volatile uint8_t *p, uint32_t v) {
    uint32_t at;
    const unsigned w = find(p, &at);
    written_any = true;
    if (!reach(w, at)) {printf("camera: %s: the phone stops: window %u register %x written without its clock\n", current, w, at); exit(1);}
    if (w == Smmu && at >= 0x80000 && (at & 4095) == 0x58) v = (get(w, at) & ~v) | 0x400;     // the format of the tables, no fault
    if (w == Tlmm) {
        const unsigned gpio = at / 0x1000;
        CHECK(gpio == 32 || gpio == 33 || (gpio >= 40 && gpio <= 43) || (gpio >= 83 && gpio <= 86) || (gpio >= 88 && gpio <= 95));
        // Never driven high, for others are on the line; only given back as it was found.
        if (gpio == 32 || gpio == 33) CHECK(at % 0x1000 == 0 ? !(v >> 9 & 1) || !(get(w, at + 4) & 2) || (!chip[0].out && !chip[1].out) : !(v & 2) || !(get(w, at - 4) >> 9 & 1) || (!chip[0].out && !chip[1].out));
        put(w, at, v);
        if (gpio == 32 || gpio == 33) busEdge();
        else watchCameras();
        return;
    }
    if (w == Gcc) CHECK(at >= 0x26000 && at <= 0x2601c);
    if (w == Cc && (at == 0 || at == 0x2000 || at == 0x4000) && !(v & 1) && get(w, at) & 1)
        for (auto &r : root) CHECK((get(Cc, r.first + 4) >> 8 & 7) == 0 || source(r.first, get(Cc, r.first + 4) >> 8 & 7) > 0);
    put(w, at, v);
    if (w == Cc) {
        static const uint32_t roots[] = {0x25020, 0x1a04c, 0x1a030, 0x2401c, 0x21004, 0x22004, 0x1c05c, 0x19004, 0x19028, 0x1904c, 0x19070, 0x1c030, 0x1c004, 0x18004, 0x18024, 0x18044, 0x18064};
        for (uint32_t r : roots) if (at == r && v & 1) {
            const double to = rate(r), from = root.count(r) ? root[r] : 19.2;
            if (to > 0 && from > 0 && domainOn()) {root[r] = to; put(w, at, v & ~1u);}      // else it never switches
        }
        // A PLL that stops takes the clocks that run from it.
        for (auto &r : root) if (rate(r.first) <= 0) r.second = 0;
        watchCameras();
    } else if (w == Cci || w == Cci0) {
        const unsigned Cci = w;
        auto &queue = engine[w == ::Cci].queue;
        for (unsigned m = 0; m < 2; ++m) for (unsigned q = 0; q < 2; ++q) if (at == 0x310 + 0x200 * m + 0x100 * q) queue[m][q].push_back(v);
        if (at == 4) {if (v == 0x0f73f3f7) put(Cci, 0xc0c, 1u << 24); for (auto &m : queue) for (auto &q : m) q.clear();}
        if (at == 0xc08) put(Cci, 0xc0c, get(Cci, 0xc0c) & ~v);
        if (at == 8) cciStart(w == ::Cci, v);
    } else if (w == Isp) {
        if (at == 0x10 && v == 0x1e) {put(w, 0x70, 1); resumed = false;}
        if (at == 0x1814 && v & 1) put(w, 0x184c, get(w, 0x184c) | 1);
        if (at == 0x308) resumed = v;
        if (at == 0x182c && v & 2) latchedPending = get(w, 0x3900) & 1 ? get(w, 0x3904) : 0;
        static const uint32_t clears[][3] = {{0x80, 0x78, 0x70}, {0x80, 0x48, 0x40}, {0x80, 0x28, 0x20}, {0x1830, 0x1840, 0x184c}, {0x3030, 0x3020, 0x3028}};
        for (auto &c : clears) if (at == c[0] && v & 1) put(w, c[2], get(w, c[2]) & ~get(w, c[1]));
    }
}

// ---- the file with the other cameras' settings ----
static std::vector<uint16_t> file;
static unsigned opened;
extern "C" int sheng_fw_open(const char *path, void **handle, uint64_t *size) {
    CHECK(!strcmp(path, "/private/var/ngpu/firmware/camera/sensors.bin"));
    if (is.noSettings) return ENOENT;
    ++opened;
    for (unsigned i = 1; i < Cameras; ++i) {
        // Numbers from 0x5000 on: one, a pause, and 18 more; then the start.
        std::vector<uint16_t> w = {0x1002, 0x0106, 7, 8, 0x0001, 0x5000, 0x1230, 0x2000 | 80, 18, 0x5002};
        for (unsigned n = 1; n < 19; ++n) w.push_back((uint16_t)(0x1230 + n));
        if (is.longSettings) {
            w.insert(w.end(), {3001, 0x6000});
            for (unsigned n = 0; n < 3001; ++n) w.push_back((uint16_t)(n * 7 + i));
        }
        for (uint16_t v : {0xf000, 0x1001, 0x0100, 1, 0x2000 | 10}) w.push_back(v);
        if (is.badSettings) w[0] = 0x1fff;
        file.insert(file.end(), {kind[i].id, (uint16_t)w.size(), 0});
        file.insert(file.end(), w.begin(), w.end());
    }
    *handle = &file;
    *size = file.size() * 2;
    return 0;
}
extern "C" int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length) {CHECK(handle == &file && !offset && length == file.size() * 2); memcpy(to, file.data(), length); return 0;}
extern "C" void sheng_fw_close(void *handle) {CHECK(handle == &file); --opened;}

// ---- the working mode: a caller that sleeps lets the service's thread run ----
static IOLock theLock;
uint64_t mach_absolute_time() {return now_us;}
IOLock *IOLockAlloc() {return &theLock;}
void IOLockLock(IOLock *lock) {CHECK(!lock->held); lock->held = 1;}
void IOLockUnlock(IOLock *lock) {CHECK(lock->held); lock->held = 0;}
static void others() {
    const unsigned ms = asteroids_camera_turn();
    IOSleep(ms ? ms : 1);
}
int IOLockSleepDeadline(IOLock *lock, void *, uint64_t deadline, int) {
    CHECK(lock->held);
    lock->held = 0;
    others();
    lock->held = 1;
    return now_us > deadline ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}

// ---- the cases ----
struct Result {int step, error; uint32_t at; bool picture; uint32_t green, lines, frames;};
static std::vector<std::string> rows;
static long number(const char *row, const char *name) {const char *p = strstr(row, name); return p ? strtol(p + strlen(name), nullptr, 0) : -999999;}
static void check_off() {
    CHECK(!beside);
    for (uint32_t at = 0x26004; at <= 0x2601c; at += 4) CHECK(!(get(Gcc, at) & 1));
    CHECK(!chip[0].out && !chip[1].out);
    for (unsigned g : {40u, 41u, 42u, 43u}) CHECK(!(get(Tlmm, g * 0x1000 + 4) & 2));
    for (unsigned g : {32u, 33u}) CHECK(get(Tlmm, g * 0x1000) == 0x203 && get(Tlmm, g * 0x1000 + 4) == 2);
    for (unsigned at : {0u, 0x2000u, 0x4000u}) CHECK(!(get(Cc, at) & 1));
    CHECK(get(Cc, 0x25004) & 1);
}
// The end of the pictures at once, and of the power when nobody came back in three seconds.
static void leave(const void *owner) {
    const uint64_t from = now_us;
    asteroids_camera_stop(owner);
    others();
    for (auto &s : sensor) CHECK(!(s.alive && s.reg[0x100]));
    while (controllerOn() && now_us - from < 5000000) others();
    CHECK(!controllerOn() && now_us - from >= 3000000 && joined && !beside);
}
static std::vector<std::pair<pid_t, const char *>> running;
static void finish(size_t most) {
    while (running.size() > most) {
        int status = 0;
        const pid_t child = wait(&status);
        for (size_t i = 0; i < running.size(); ++i) if (running[i].first == child) {
            if (status) {++failed; printf("camera: %s: failed\n", running[i].second);}
            running.erase(running.begin() + i);
            break;
        }
    }
}
template <class Set, class Then> static void test(const char *name, Set set, Then then) {
    fflush(stdout);
    const pid_t child = fork();
    if (!child) {
        alarm(60);
        current = name;
        failed = 0;
        set();
        for (unsigned i = 0; i < Windows; ++i) window[i] = (uint8_t *)calloc(1, place[i].size);
        put(Cc, 0x25004, 1);
        for (unsigned g : {32u, 33u}) {put(Tlmm, g * 0x1000, 0x203); put(Tlmm, g * 0x1000 + 4, 2);}   // as on the phone
        put(Isp, 0, 0x60060000); put(Isp, 0x1800, 0x60060000);
        put(Smmu, 0, 1u << 10); put(Smmu, 0x20, 1u << 30 | 1u << 27 | 96); put(Smmu, 0x24, 6u << 28 | 64); put(Smmu, 0x28, 1u << 12 | 5u << 8 | 2u << 4);
        for (unsigned i = 0; i < (is.smmuBusy ? 96u : 9u); ++i) {put(Smmu, 0x800 + 4 * i, 1u << 31 | (0x20 + i)); put(Smmu, 0xc00 + 4 * i, 1 + i % 60);}
        asteroids_camera_probe();
        char row[512];
        for (unsigned i = 0; i < 50 && asteroids_camera_row(i, row, sizeof row) > 0; ++i) {CHECK(strlen(row) < sizeof row - 1); rows.push_back(row);}
        if (getenv("CAMERA_LOG")) for (auto &r : rows) puts(r.c_str());
        Result r = {};
        if (!rows.empty() && is.level < 6) {
            const char *a = rows[0].c_str(), *b = rows[2].c_str();
            r = {(int)number(a, "st="), (int)number(a, "err="), (uint32_t)strtoul(strstr(a, " at ") + 4, nullptr, 16), rows.size() > 3, 0, (uint32_t)number(b, "lines "), (uint32_t)number(b, "frames ")};
            unsigned mean[3] = {};
            sscanf(strstr(b, "mean"), "mean %u %u %u", &mean[0], &mean[1], &mean[2]);
            r.green = mean[1];
        }
        then(r);
        check_off();
        fflush(stdout);
        _exit(failed ? 1 : 0);
    }
    running.push_back({child, name});
    finish(5);
}
int main(int argc, char **argv) {
    const auto as = [] {};
    static int me, other;
    static uint64_t got[5], shape[5];
    CHECK(camera_rail_code(4, 1804) == 55 && camera_rail_code(4, 2700) == 167 && camera_rail_code(3, 2204) == 105 && camera_rail_code(1, 1000) == 124 && camera_rail_code(2, 1200) == 149 && camera_rail_code(5, 3100) == 217 && camera_rail_code(5, 2804) == 180);
    CHECK(camera_rail_code(2, 1804) < 0 && camera_rail_code(4, 3300) < 0 && camera_rail_code(8, 1804) < 0 && camera_rail_code(4, 1800) < 0);
    CHECK(camera_settle(360000000, 300000000) == 0x16);
    test("nothing asked", [] {is.level = 0;}, [](Result) {CHECK(rows.empty() && !written_any);});
    test("look only", [] {is.level = 1;}, [](Result r) {CHECK(r.step == CameraStepDone && !r.error && !written_any);});
    test("regulator chips", [] {is.level = 2;}, [](Result r) {CHECK(r.step == CameraStepDone && !r.error && strstr(rows[0].c_str(), "chips 0d03 on 80 1, 0d03 on 80 1"));});
    test("all IDs", [] {is.level = 3;}, [](Result r) {CHECK(!r.error && strstr(rows[0].c_str(), "wide 1a: 0355 (0) tele 2d: 38e5 (0)") && strstr(rows[1].c_str(), "main 10: 08e9 (0) front 3d: 4841 (0)") && !r.picture);});
    test("test picture", [] {is.level = 4;}, [](Result r) {CHECK(!r.error && r.picture && rows.size() == 33 && strstr(rows[2].c_str(), "bars WYCGMRBK") && r.frames == 5);});
    test("a picture", as, [&](Result r) {
        CHECK(!r.error && r.picture && r.green > 64 + 120 && r.green < 64 + 300);
        if (argc > 1) if (FILE *f = fopen(argv[1], "w")) {for (auto &row : rows) fprintf(f, "%s\n", row.c_str()); fclose(f);}
    });
    test("dark", [] {is.light = 0.02;}, [](Result r) {CHECK(!r.error && r.lines > 5000 && r.green > 64 + 100);});
    test("no light", [] {is.light = 0;}, [](Result r) {CHECK(!r.error && r.picture && r.green == 64);});
    test("bright", [] {is.light = 60;}, [](Result r) {CHECK(!r.error && r.lines < 100 && r.green < 64 + 300);});
    test("colours in another order", [] {is.swapped = true;}, [](Result r) {CHECK(r.step == CameraStepBars && r.error && r.picture && strstr(rows[2].c_str(), "bars WCYGMBRK"));});
    test("a chip is missing", [] {is.noChip = true;}, [](Result r) {CHECK(r.step == CameraStepSupplies && r.error == -6 && r.at == 0x35);});
    test("a chip does not move", [] {is.noMove = true;}, [](Result r) {CHECK(r.step == CameraStepSupplies && r.error && r.at == 0x61);});
    test("the bus is held", [] {is.stuckClock = true;}, [](Result r) {CHECK(r.step == CameraStepSupplies && r.error == -60);});
    test("a voltage that reads otherwise", [] {is.badVoltage = true;}, [](Result r) {CHECK(r.step == CameraStepPower && r.error == -5);});
    test("an output that does not stay on", [] {is.overload = true;}, [](Result r) {CHECK(r.step == CameraStepPower && r.error == -5 && r.at == 3);});
    test("no rails", [] {is.noRails = true;}, [](Result r) {CHECK(r.step == CameraStepRails && r.error == -60);});
    test("no clock from the chip", [] {is.gccStuck = true;}, [](Result r) {CHECK(r.step == CameraStepClocks && r.error == -60 && r.at == 0x26004);});
    test("a PLL does not start", [] {is.noLock = true;}, [](Result r) {CHECK(r.step == CameraStepClocks && r.error == -60 && r.at == 0);});
    test("no ultrawide", [] {is.level = 3; is.noWide = true;}, [](Result r) {CHECK(r.step == CameraStepSensor && r.error == -6 && strstr(rows[0].c_str(), "tele 2d: 38e5 (0)"));});
    test("no tele", [] {is.level = 3; is.noTele = true;}, [](Result r) {CHECK(!r.error && strstr(rows[0].c_str(), "wide 1a: 0355 (0) tele 00: 0000"));});
    test("another sensor", [] {is.otherId = true;}, [](Result r) {CHECK(r.step == CameraStepSensor && r.error == -6 && strstr(rows[0].c_str(), "wide 1a: 0555"));});
    test("no frames", [] {is.silent = true;}, [](Result r) {CHECK(r.step == CameraStepStream && r.error == -60 && !r.picture && strstr(rows[2].c_str(), "sensor 1 |"));});
    test("a frame too long", [] {is.tall = true;}, [](Result r) {CHECK(r.step == CameraStepStream && r.error == -14);});
    test("no room in the SMMU", [] {is.smmuBusy = true;}, [](Result r) {CHECK(r.step == CameraStepMemory && r.error);});
    test("working mode", [] {is.level = 6;}, [&](Result) {
        CHECK(!written_any && asteroids_camera_memory());
        CHECK(asteroids_camera_next(&me, 0, 100, got) == -ENXIO);                       // nobody started it
        CHECK(!asteroids_camera_start(&me, 0, 1000 * 16, 512, shape) && !asteroids_camera_start(&me, 0, 1000 * 16, 512, shape));
        uint64_t last = 0, first = 0, held = 9;
        for (unsigned i = 0; i < 60; ++i) {
            int rc;
            while ((rc = asteroids_camera_next(&me, last, 100, got)) == 1) CHECK(now_us < 10000000);
            CHECK(!rc && got[0] < CAMERA_SLOTS && got[1] > last && got[2] <= now_us);
            if (!first) first = now_us;
            const uint8_t *raw = cpu + got[0] * shape[3];
            if (i % 20 == 5) {
                // A slow reader: the picture it has stays as it is, and the others go on.
                const std::vector<uint8_t> before(raw, raw + CAMERA_FRAME);
                held = got[0];
                const unsigned were = frame;
                for (const uint64_t from = now_us; now_us - from < 330000;) {others(); clean(raw, CAMERA_FRAME);}
                CHECK(!memcmp(before.data(), raw, CAMERA_FRAME) && frame >= were + 8);
            }
            last = got[1];
            if (i == 30) CHECK(!asteroids_camera_expose(&me, 500 * 16));
            if (i == 40) CHECK(got[3] == 500 * 16 && word(sensor[0], 0x202) == 500 && word(sensor[0], 0x204) == 0);
            if (i == 41) CHECK(!asteroids_camera_expose(&me, 5214 * 64));
            if (i == 50) CHECK(got[3] == 5214 * 64 && word(sensor[0], 0x202) == 5214 && word(sensor[0], 0x204) == 768);
        }
        CHECK(held < 3 && (now_us - first) / 33000 < 60 + 3 * 60 && last >= 60);         // no frame is waited for in vain
        CHECK(asteroids_camera_next(&me, last, 5, got) == 1);
        struct asteroids_camera_drawing ask = {};
        uint64_t at[4];
        CHECK(asteroids_camera_draw(&me, &ask, at) == 7 && asteroids_camera_draw(&other, &ask, at) == -EPERM);
        asteroids_camera_stop(&other);                                                   // not his
        CHECK(!asteroids_camera_next(&me, last, 100, got));
        CHECK(!asteroids_camera_start(&other, 0, 1000 * 16, 512, shape) && asteroids_camera_next(&me, last, 100, got) == -ENXIO && asteroids_camera_expose(&me, 100) == -ENXIO);
        CHECK(!asteroids_camera_next(&other, 0, 100, got));
        leave(&other);
        check_off();
        // Again, and to the end of the case.
        CHECK(!asteroids_camera_start(&me, 0, 1000 * 16, 512, shape));
        int rc;
        while ((rc = asteroids_camera_next(&me, got[1], 100, got)) == 1) {}
        CHECK(!rc);
        leave(&me);
        char row[512];
        for (unsigned i = 0; i < 500; ++i) {char text[32]; asteroids_camera_log(text, (size_t)snprintf(text, sizeof text, "message\n%u", i));}
        unsigned told = 0;
        while (asteroids_camera_line(row, sizeof row) > 0) ++told;
        CHECK(told == 192 && strstr(row, "500 message 499"));
        CHECK(asteroids_camera_row(0, row, sizeof row) > 0 && strstr(row, "wanted 0 camera 0 open 0 starts 2 err 0"));
    });
    static const auto pictures = [&](unsigned which, unsigned count) {        // of this camera, whole, one after the other
        const unsigned width[] = {1600, 4096, 4080, 3280}, height[] = {1200, 3072, 3072, 2464}, order[] = {0, 2, 1, 2 + 256};
        const uint64_t before = now_us;
        CHECK(!asteroids_camera_start(&me, which, 1000 * 16, 512, shape));
        CHECK(shape[0] == width[which] && shape[1] == height[which] && shape[2] == width[which] / 4 * 5 && shape[4] == order[which]);
        uint64_t last = 0;
        for (unsigned i = 0; i < count; ++i) {
            int rc;
            while ((rc = asteroids_camera_next(&me, last, 100, got)) == 1) CHECK(now_us - before < 5000000);
            CHECK(!rc && got[1] > last);
            if (rc) return;
            last = got[1];
            const uint8_t *raw = cpu + got[0] * shape[3];
            const size_t bytes = ((shape[2] + 15) & ~15u) * shape[1];
            if (which) CHECK(raw[0] >> 6 == which && !memcmp(raw, raw + 1, bytes - 1));
            if (i == 2) CHECK(!asteroids_camera_expose(&me, 3000 * 16));
            if (i == 6 && which) CHECK(got[3] == 3000 * 16 && std::abs(word(sensor[which], 0x202) * kind[which].line_us - 3000 * 6.4) < 7 && word(sensor[which], 0x204) == 32);
            if (i == 6) CHECK(!asteroids_camera_expose(&me, 5214 * 64));
            if (i == 10 && which) CHECK(std::abs(word(sensor[which], 0x202) * kind[which].line_us * word(sensor[which], 0x204) / 32 - 5214 * 6.4 * 4) < 5214 * 6.4 * 0.13);
            if (i == 10) CHECK(!asteroids_camera_expose(&me, 5214 * 256));
            if (i == 13 && which) CHECK(word(sensor[which], 0x202) == kind[which].lines - 16 && word(sensor[which], 0x204) > 400);
        }
    };
    test("every camera, one after the other", [] {is.level = 6;}, [&](Result) {
        for (unsigned which : {2u, 0u, 3u, 1u, 2u, 1u, 3u, 0u}) pictures(which, 14);
        CHECK(!opened && asteroids_camera_start(&me, 4, 1000 * 16, 512, shape) == -EINVAL);
        leave(&me);
        char row[512];
        CHECK(asteroids_camera_row(0, row, sizeof row) > 0 && strstr(row, "wanted 0 camera 0 open 0 starts 8 err 0"));
    });
    // The lens: where it goes, how a frame tells, and that a camera without one is as good as before.
    static const auto next = [&](uint64_t last) {
        int rc;
        while ((rc = asteroids_camera_next(&me, last, 100, got)) == 1) CHECK(now_us < 60000000);
        CHECK(!rc);
        return got[1];
    };
    test("the lenses", [] {is.level = 6;}, [&](Result) {
        for (unsigned which : {2u, 1u, 2u, 0u, 1u, 3u}) {
            CHECK(!asteroids_camera_start(&me, which, 1000 * 16, 512, shape));
            const Lens &l = lens[which];
            uint64_t last = next(next(next(0)));
            if (!kind[which].motor.mv) {CHECK(got[4] == ASTEROIDS_CAMERA_NO_LENS && !asteroids_camera_focus(&me, 700)); last = next(last); CHECK(got[4] == ASTEROIDS_CAMERA_NO_LENS); continue;}
            CHECK(got[4] == 512 && l.at == 512 && l.moves == 1);
            for (unsigned to : {560u, 130u, 1023u, 5000u, 0u, 512u, 700u}) {
                CHECK(!asteroids_camera_focus(&me, to));
                const unsigned want = std::min(to, 1023u);
                unsigned frames = 0;
                while (got[4] != want && ++frames < 20) {
                    last = next(last);
                    CHECK((got[4] & 0xffff) <= 1023 && (got[4] & ~0xffffu) <= ASTEROIDS_CAMERA_LENS_MOVED);
                    if (got[4] == want) CHECK(l.at == want);
                }
                CHECK(got[4] == want && frames <= 11);
                const unsigned moves = l.moves;
                last = next(next(last));
                CHECK(got[4] == want && l.moves == moves);
            }
            CHECK(l.least == 0 && l.most == 1023 && asteroids_camera_focus(&other, 3) == -ENXIO);
        }
        CHECK(!asteroids_camera_start(&me, 2, 1000 * 16, 512, shape));
        CHECK(!asteroids_camera_focus(&me, 900));
        for (uint64_t i = 0, last = 0; i < 6; ++i) last = next(last);
        leave(&me);
        CHECK(!lens[1].on && !lens[2].on && lens[2].at == 512 && lens[2].most == 900);
    });
    for (unsigned how = 0; how < 3; ++how) {
        static unsigned kept;
        kept = how;
        test(how == 0 ? "no lens" : how == 1 ? "no power for the lens" : "the lens stops", [] {is.level = 6; is.noLens = kept == 0; is.noLensPower = kept == 1; is.lensDies = kept == 2 ? 6 : 0;}, [&](Result) {
            for (unsigned which : {2u, 1u}) {
                CHECK(!asteroids_camera_start(&me, which, 1000 * 16, 512, shape));
                uint64_t last = next(0);
                CHECK((got[4] == ASTEROIDS_CAMERA_NO_LENS) == (kept != 2) && !asteroids_camera_focus(&me, 200));
                for (unsigned i = 0; i < 8; ++i) last = next(last);
                CHECK(got[4] == ASTEROIDS_CAMERA_NO_LENS);
                char row[512];
                CHECK(asteroids_camera_row(3, row, sizeof row) > 0 && strstr(row, "lens ffff (") && !strstr(row, "lens ffff (0)"));
                pictures(which, 5);
            }
            leave(&me);
            CHECK(!lens[1].on && !lens[2].on);
        });
    }
    // A switch: the other rear cameras get ready beside the one in use, which loses no picture by it, and then it is quick.
    static const auto quick = [&](unsigned which, uint64_t most) {
        const uint64_t before = now_us;
        const unsigned were = sensor[which].written, exposure = 2000 * 16;
        CHECK(!asteroids_camera_start(&me, which, exposure, 600, shape));
        const uint64_t last = next(0);
        if (getenv("CAMERA_LOG")) printf("camera %u after %llu ms\n", which, (unsigned long long)(now_us - before) / 1000);
        CHECK(now_us - before < most * 1000 && got[3] == exposure && sensor[which].written - were < 12);
        CHECK(std::abs(sensor[which].lit * kind[which].line_us - 2000 * 6.4) < 7);       // the first picture has it already
        CHECK(cpu[got[0] * shape[3]] >> 6 == which || !which);
        return last;
    };
    static const auto steady = [&](uint64_t last, unsigned count) {
        for (uint64_t time = got[2]; count--; time = got[2]) {last = next(last); CHECK(got[2] - time < 50000);}
        return last;
    };
    test("a switch", [] {is.level = 6; is.longSettings = true;}, [&](Result) {
        CHECK(!asteroids_camera_start(&me, 2, 16000, 512, shape));
        uint64_t last = steady(next(0), 60);
        CHECK(sensor[1].alive && sensor[0].alive && !sensor[3].alive && !lens[1].on);
        char row[512];
        CHECK(asteroids_camera_row(2, row, sizeof row) > 0 && strstr(row, "ready 4440"));
        last = steady(quick(1, 150), 20);
        CHECK(!lens[2].on && lens[2].at == 512 && lens[1].on && lens[1].at == 600);
        last = quick(2, 150);
        last = quick(1, 250);                                     // before the lens was back
        steady(last, 8);
        asteroids_camera_stop(&me);
        for (unsigned i = 0; i < 20; ++i) others();
        CHECK(!lens[1].on && !lens[2].on && sensor[0].alive);
        steady(quick(0, 150), 5);
        // The front camera from its start, and the others stay.
        pictures(3, 14);
        CHECK(sensor[1].alive);
        steady(quick(2, 150), 5);
        leave(&me);
        CHECK(!opened);
    });
    test("a switch before the other one is ready", [] {is.level = 6; is.longSettings = true;}, [&](Result) {
        for (unsigned after : {1u, 2u, 3u, 4u, 5u, 9u, 20u}) {
            CHECK(!asteroids_camera_start(&me, 2, 16000, 512, shape));
            steady(next(0), after);
            pictures(1, 5);
            leave(&me);
            check_off();
        }
    });
    test("ready, but silent", [] {is.level = 6; is.fromStart = true;}, [&](Result) {
        pictures(2, 14);
        pictures(1, 14);                                          // at the second try, from its start
        char row[512];
        CHECK(asteroids_camera_row(0, row, sizeof row) > 0 && strstr(row, "starts 3 err -60"));
        const uint64_t before = now_us;
        pictures(2, 14);
        pictures(1, 1);
        CHECK(now_us - before < 1500000 && !sensor[2].alive);      // and never again the short way
        leave(&me);
    });
    test("no tele beside the main camera", [] {is.level = 6; is.noTele = true;}, [&](Result) {
        CHECK(!asteroids_camera_start(&me, 2, 16000, 512, shape));
        steady(next(0), 30);
        CHECK(!volts(1, 1) && sensor[0].alive);
        char row[512];
        CHECK(asteroids_camera_row(1, row, sizeof row) > 0 && strstr(row, "st=10 err=0"));
        leave(&me);
    });
    static const auto refused = [&](unsigned which) {
        int rc;
        CHECK(!asteroids_camera_start(&me, which, 1000 * 16, 512, shape));
        while ((rc = asteroids_camera_next(&me, 0, 1000, got)) == 1) {}
        return rc;
    };
    test("the second set of values", [] {is.level = 6; is.link = 1;}, [&](Result) {pictures(2, 3); pictures(1, 3); pictures(3, 3); pictures(2, 3); leave(&me);});
    test("the third set of values", [] {is.level = 6; is.link = 2;}, [&](Result) {pictures(1, 3); pictures(0, 3); pictures(1, 3); leave(&me);});
    test("no main camera", [] {is.level = 6; is.noMain = true;}, [&](Result) {CHECK(refused(2) == -6); pictures(3, 3); pictures(0, 3); leave(&me);});
    test("the main camera sends nothing", [] {is.level = 6; is.quietLarge = true;}, [&](Result) {pictures(0, 3); CHECK(refused(2) == -60); pictures(0, 3); leave(&me);});
    test("no settings", [] {is.level = 6; is.noSettings = true;}, [&](Result) {CHECK(refused(2) == -2); pictures(0, 3); leave(&me);});
    test("broken settings", [] {is.level = 6; is.badSettings = true;}, [&](Result) {CHECK(refused(1) == -22);});
    test("little memory", [] {is.level = 6; is.littleMemory = true;}, [&](Result) {pictures(0, 3); CHECK(refused(3) == -ENOMEM); pictures(0, 3); leave(&me);});
    test("working mode, the camera stops", [] {is.level = 6; is.quietAfter = 8;}, [&](Result) {
        CHECK(!asteroids_camera_start(&me, 0, 1000 * 16, 512, shape));
        int rc;
        uint64_t last = 0;
        while (!(rc = asteroids_camera_next(&me, last, 1000, got)) || rc == 1) last = got[1];
        CHECK(rc == -60 && last == 8);
        others();
        char row[512];
        CHECK(asteroids_camera_row(0, row, sizeof row) > 0 && strstr(row, "wanted 0 camera 0 open 0 starts 3 err -60"));
        CHECK(asteroids_camera_row(4, row, sizeof row) > 0 && strstr(row, "[camera] 6 st=10 err=-60"));
    });
    test("the lights", [] {is.level = 6; lamp.reg[LightType] = 0x18; lamp.reg[LightType + 1] = 7;}, [&](Result) {
        const auto both = [](double ma) {return milliamps(0) == ma && milliamps(3) == ma;};
        CHECK(!asteroids_camera_light(&me, 0, 0) && !lamp.opened);                     // he never switched them on
        lamp.reg[LightStep] = LightBoth, lamp.reg[LightCurrent] = lamp.reg[LightCurrent + 3] = 29, lamp.reg[LightModule] = 0x80, lamp.reg[LightOn] = LightBoth;
        CHECK(both(150) && !asteroids_camera_darken() && both(0));                     // but somebody did before a restart
        lamp.gaps = 0;
        CHECK(!asteroids_camera_light(&me, 50, 0) && both(50));
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100) && !lamp.gaps);        // brighter without a gap
        CHECK(!asteroids_camera_light(&me, 5000, 0) && both(150) && !lamp.gaps);
        CHECK(!asteroids_camera_light(&me, 1, 0) && both(5) && !lamp.gaps);
        for (int i = 0; i < 30; i++) {
            now_us += 2000000;
            CHECK(!asteroids_camera_light(&me, 1, 0) && asteroids_camera_darken() == 1000 && both(5));   // as the plug-in asks
        }
        CHECK(!asteroids_camera_light(&other, 0, 0) && both(5));                       // not his
        pictures(0, 3);
        leave(&me);
        CHECK(both(5));                                                                // iOS's torch goes on without a camera
        CHECK(!asteroids_camera_light(&me, 600, 300) && both(600));
        now_us += 299000;
        CHECK(both(600));
        now_us += 2000;
        CHECK(both(0));                                                                // by itself
        CHECK(asteroids_camera_light(&me, 600, 300) == -EBUSY && both(0));
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));                      // the torch does not wait for that,
        CHECK(asteroids_camera_light(&me, 600, 300) == -EBUSY && both(100));           // and stays
        now_us += 1000000;
        CHECK(!asteroids_camera_light(&me, 100000, 100000) && both(600));
        now_us += 639000;
        CHECK(both(600));
        now_us += 2000;
        CHECK(both(0));
        CHECK(!asteroids_camera_light(&me, 0, 0) && !lamp.reg[LightOn] && !lamp.reg[LightModule]);
        now_us += 1000000;
        lamp.reg[LightState] = LightWarm;
        CHECK(!asteroids_camera_light(&me, 600, 300) && both(300));
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(50));
        for (uint8_t hot : {1, 0x10, 0x40}) {
            lamp.reg[LightState] = 0;
            CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));
            lamp.reg[LightState] = hot;
            CHECK(asteroids_camera_light(&me, 100, 0) && both(0) && !lamp.reg[LightModule]);
        }
        lamp.reg[LightState] = 0;
        lamp.shorted = true;
        CHECK(asteroids_camera_light(&me, 100, 0) == LightBroken && both(0));
        lamp.shorted = false;
        char row[512];
        CHECK(asteroids_camera_row(0, row, sizeof row) > 0 && strstr(row, "light 0 mA, 3 flashes, state 0 40: -4"));
        lamp.reg[LightType + 1] = 4;                                                   // another chip: nothing is written
        lamp.reg[LightCurrent] = 0x55;
        CHECK(asteroids_camera_light(&me, 100, 0) == LightNoChip && lamp.reg[LightCurrent] == 0x55);
        lamp.reg[LightType + 1] = 7;
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));
        lamp.silent = true;
        CHECK(asteroids_camera_light(&me, 0, 0) == LightNoAnswer && both(100));        // it did not go off,
        lamp.silent = false;
        CHECK(!asteroids_camera_light(&me, 0, 0) && both(0));                          // so the next one tries again
        CHECK(!asteroids_camera_darken());
        CHECK(!asteroids_camera_light(&me, 100, 0));                                   // the program hangs
        now_us += 9999000;
        CHECK(asteroids_camera_darken() == 1000 && both(100));
        now_us += 2000;
        CHECK(!asteroids_camera_darken() && both(0) && !lamp.reg[LightModule]);
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));
        lamp.silent = true;
        CHECK(asteroids_camera_light(&me, 0, 0) == LightNoAnswer && both(100));        // it ended, and they did not go off
        for (int i = 1; i <= 12; i++) CHECK(asteroids_camera_darken() == (i < 10 ? 1000 : 60000) && both(100));
        lamp.silent = false;
        CHECK(!asteroids_camera_darken() && both(0));
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));
        lamp.mute = true;                                                              // the chip can be written, but not read
        CHECK(!asteroids_camera_light(&me, 0, 0) && both(0));
        lamp.mute = false;
        CHECK(!asteroids_camera_light(&me, 100, 0) && both(100));
        lamp.silent = true;
        CHECK(asteroids_camera_light(&me, 100, 0) == LightNoAnswer && both(100));      // nor does one that fails stay on
        lamp.silent = false;
        CHECK(!asteroids_camera_darken() && both(0));
        lamp.silent = true;
        CHECK(asteroids_camera_light(&me, 100, 0) == LightNoAnswer);
        lamp.gone = true;
        CHECK(asteroids_camera_light(&me, 100, 0) == -ENXIO);
    });
    test("working mode, no camera", [] {is.level = 6; is.noWide = true;}, [&](Result) {
        CHECK(!asteroids_camera_start(&me, 0, 1000 * 16, 512, shape));
        int rc;
        while ((rc = asteroids_camera_next(&me, 0, 1000, got)) == 1) {}
        CHECK(rc == -6);
    });
    finish(0);
    printf("camera: %s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
