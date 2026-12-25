// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mobile data on the Nothing Phone (3a): see ModemIpa.h.
//
// What it does, in order. Before the modem starts: the IPA's clock, its firmware (ipa_fws, PAS 15, from the phone's firmware partition), a
// translating domain on the apps SMMU for its stream 0x4a0 with one block of memory at 0x20000000, the four rings of the GSI (commands,
// the default destination, packets to and from the modem), the settings of the IPA and the empty tables in its own memory. Then the
// handshake with the modem's IPA service (0x31), and the two packet channels once the bridge has agreed on the data format (WDA).
//
// The method is that of UniXNU's QcomSdx70Baseband (ipa/ and transport/, for IPA 5.5 of the SM8550; its message and rule encoders are used
// here). The numbers of IPA 5.2 are not those of 5.5: registers, channels, memory map and limits were taken from Linux's data for this chip
// (drivers/net/ipa: reg/ipa_reg-v5.0.c, reg/gsi_reg-v5.0.c, data/ipa_data-v5.2.c, milos.dtsi) and checked against the stock device tree
// (qcom,ipa-hw-ver 0x17, streams, the firmware's memory, qcom,additional-mapping, qcom,ipa-q6-smem-size).
//
// The rings are polled: no interrupt of the IPA or the GSI is enabled.
//
// package/tests/modem_ipa.sh runs this file on the Mac against a pretended GSI, IPA, SMMU, cache and modem (modem_ipa_host.h).
#ifdef KERNEL
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#else
#include "modem_ipa_host.h"
#endif
#include "AppsSmmuLock.h"
#include "ArmSmmu4KProgram.h"
#include "AsteroidsRemote.h"
#include "ModemIpa.h"
#include "QcomIpaConfig.h"
#include "QcomIpaNotify.h"
#include "QcomIpaRule.h"
#include "QcomIpaStats.h"
#include "Sm8550AppsSmmu.h"
#include "XiguaBasebandTx.h"
extern "C" volatile uint32_t native_xigua_data[24];   // ModemBaseband.cpp

namespace {
namespace R = asteroids_remote;
enum Stage {StClock = 1, StFirmware, StMemory, StDomain, StRings, StSettings, StTables, StInitSent, StInitDone, StComplete, StOpen};
constexpr uint64_t kRegisters = 0x03f40000, kGsi = 0x03e04000, kSmem = 0x81d00000;
constexpr uint32_t kSram = 0x10000, kSramBytes = 0x5000, kGsiBytes = 0xfc000;
constexpr uint64_t kFirmware = 0x9ea80000, kFirmwareBytes = 0x10000, kMetadata = 0x9db00000;   // the latter: the modem's too, before its turn
constexpr uint32_t kPas = 15, kItem = 497, kItemBytes = 0xb000;
constexpr uint32_t kImem = 0x14683000, kImemBytes = 0x2000;
constexpr uint16_t kStream = 0x4a0;

// The block of memory, as the IPA sees it at kIova: rings (0x2000 each: transfers, then completions), command payloads, zeros, the images of
// the tables, their pointers, the rules, packets out, packets in.
constexpr uint32_t kIova = 0x20000000, kPayload = 0x8000, kZero = 0x9000, kRoutes = 0xa000, kFilters = 0xa100, kPointers = 0xb000;
constexpr uint32_t kRules = 0xc000, kOut = 0x10000, kOutBytes = 2048, kOuts = 64, kIn = 0x30000, kInBytes = 4096, kIns = 128;
constexpr uint32_t kArena = kIn + kIns * kInBytes, kTablePages = 8, kRing = 256;

// The memory of the IPA (ipa_data-v5.2.c), and how the modem shares it.
constexpr uint32_t kFilterEntries = 0x484;   // the pipes with filters: 2 (packets to the modem), 7 and 10 (the modem's)
constexpr unsigned kRouteCount = 19, kModemRoutes = 11, kFilterCount = 1 + 3;
constexpr uint32_t kModemHeader = 0x708, kModemHeaderBytes = 0x240, kHeaders = 0x420, kContexts = 0xb40, kModemContexts = 0xb20, kContextBytes = 0xd20;
constexpr uint32_t kModemPart = 0x2898, kModemPartBytes = 0xd48;
enum Table {FilterV4Hash = 0x288, FilterV4 = 0x308, FilterV6Hash = 0x388, FilterV6 = 0x408, RouteV4Hash = 0x488, RouteV4 = 0x528, RouteV6Hash = 0x5c8, RouteV6 = 0x668};
constexpr uint8_t kPipeOut = 2, kPipeCommand = 9, kPipeDefault = 11, kPipeIn = 18;

struct Window {IOMemoryMap *map; volatile uint8_t *va; uint64_t size;};
struct Ring {uint8_t channel, pipe, out; uint32_t made, done;};
enum {Command, Default, Out, In, Rings};

struct Ipa {
    int32_t stage, error;
    unsigned level;
    ModemIpaSend send;
    Window reg, gsi, smmu;
    IOBufferMemoryDescriptor *memory;
    uint8_t *va;
    Ring ring[Rings];
    ArmSmmu4KRange range[3];
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KContextConfig context;
    sm8550_apps_smmu_domain domain;
    uint32_t smemAt, flavor, shared, firmware, faults, gsiError;
    int32_t kib, scm;
    // the talk
    ci_handshake talk;
    MarbleFilterCache filters;
    uint32_t node, port, subscriber, asked, tries, uc, requests, unknown, lastRequest, initError, configs, differs, differsAt, differsRead;
    int32_t published[12], notified, format;   // published: as QcomIpaNotify.h reads it
    // packets
    uint32_t busyUntil, sentAt, checkedAt;
    uint32_t in, inBad, inLate, out, outRefused;
    uint64_t inBytes, outBytes, used, most;   // used: of the limit, both ways, as sent and received
};
Ipa *gIpa;
void (*gReceive)(uint32_t, const uint8_t *, uint32_t, uint32_t);

uint32_t now() {
    uint64_t ticks = 0, ns = 0;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return (uint32_t)(ns / 1000000);
}
#ifdef KERNEL
void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
uint32_t load32(const volatile uint8_t *at) {return *reinterpret_cast<const volatile uint32_t *>(at);}
uint64_t load64(const volatile uint8_t *at) {return *reinterpret_cast<const volatile uint64_t *>(at);}
void store32(volatile uint8_t *at, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(at) = value;}
void store64(volatile uint8_t *at, uint64_t value) {*reinterpret_cast<volatile uint64_t *>(at) = value;}
void clean(const volatile void *start, size_t length) {   // to memory, and out of the caches: for both directions
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    barrier();
}
#endif
bool mapWindow(Window &w, uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    w.size = size;
    return w.va != nullptr;
}
uint32_t rd(const Window &w, uint64_t at) {return load32(w.va + at);}
void wr(const Window &w, uint64_t at, uint32_t value) {barrier(); store32(w.va + at, value); barrier();}
int fail(int step, int error) {
    gIpa->error = error;
    gIpa->stage = -step;
    IOLog("modem data: step %d failed: %d\n", step, error);
    return error;
}
uint32_t sram(uint32_t at) {return rd(gIpa->reg, kSram + at);}

// ---- the translation (one table for good; the uC's stream 0x4a2 stays unrouted) ----
uint32_t smmuRead(void *, uint32_t at) {return rd(gIpa->smmu, at);}
void smmuWrite(void *, uint32_t at, uint32_t value) {wr(gIpa->smmu, at, value);}
const ArmSmmu4KIo kIo = {nullptr, (size_t)SM8550_APPS_SMMU_SIZE,
    [](void *, size_t at, uint32_t *value) {*value = rd(gIpa->smmu, at); return 0;},
    [](void *, size_t at, uint64_t *value) {*value = load64(gIpa->smmu.va + at); return 0;},
    [](void *, size_t at, uint32_t value) {wr(gIpa->smmu, at, value); return 0;},
    [](void *, size_t at, uint64_t value) {barrier(); store64(gIpa->smmu.va + at, value); barrier(); return 0;},
    [](void *) {barrier(); return 0;}};
int memory(const QcomSmemPartition &part) {
    Ipa &p = *gIpa;
    uint32_t bytes = 0;
    int rc = R::allocItem(part, kItem, kItemBytes);
    volatile uint8_t *item = rc ? nullptr : R::item(part, kItem, &bytes);
    if (!item || bytes != kItemBytes) return rc ? rc : -ENOENT;
    p.smemAt = (uint32_t)(item - R::smem().base);
    // The header of the statistics the modem looks for; kept when an earlier start in this boot has made it.
    volatile uint32_t *stats = reinterpret_cast<volatile uint32_t *>(item);
    if (stats[0] != 12 && marble_ipa_stats_init(stats, bytes)) return -EINVAL;
    p.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, kArena + kTablePages * 4096, 0xffffff000ull);
    if (!p.memory || p.memory->prepare() != kIOReturnSuccess) return -ENOMEM;
    p.va = static_cast<uint8_t *>(p.memory->getBytesNoCopy());
    bzero(p.va, kArena + kTablePages * 4096);
    return 0;
}
int domain() {
    static const uint8_t oas[6] = {32, 36, 40, 42, 44, 48};
    Ipa &p = *gIpa;
    IOByteCount length = 0;
    const uint64_t pa = p.memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!pa || (pa & 4095) || length < kArena + kTablePages * 4096) return -ENOMEM;
    AppsSmmuLock guard;
    if (!guard.ready()) return -EBUSY;
    const sm8550_apps_smmu_io io = {nullptr, smmuRead, smmuWrite};
    int rc = sm8550_apps_smmu_pick(&io, &kStream, 1, &p.domain);
    if (rc) return rc;
    const unsigned code = (p.domain.id2 >> 4) & 15;
    if (code > 5) return -ENOTSUP;
    const uint64_t smem = kSmem + (p.smemAt & ~4095u), span = ((p.smemAt & 4095) + kItemBytes + 4095) & ~4095u;
    p.range[0] = {kImem, kImem, kImemBytes, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    p.range[1] = {kIova, pa, kArena, ArmSmmu4KRead | ArmSmmu4KWrite, 1, 3};
    p.range[2] = {smem, smem, span, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    p.config = {32, oas[code], pa + kArena, kArena / 4096 + 32};
    if ((rc = ArmSmmu4KBuild(&p.config, p.range, 3, reinterpret_cast<uint64_t *>(p.va + kArena), kTablePages, &p.tables))) return 1000 + rc;
    clean(p.va, kArena + kTablePages * 4096);
    p.context.lower = &p.config;
    p.context.lower_tables = &p.tables;
    p.context.id0 = p.domain.id0;
    p.context.id2 = p.domain.id2;
    p.context.asid = p.domain.asid;
    ArmSmmu4KProgramResult result = {};
    if ((rc = ArmSmmu4KProgramDisabledContext(&kIo, p.domain.bank, &p.context, 100000, &result))) return 2000 + rc;
    return sm8550_apps_smmu_route(&io, &p.domain);
}
// A translation fault, or an error the GSI has noted: 0 when neither.
int trouble() {
    Ipa &p = *gIpa;
    p.faults = rd(p.smmu, (p.domain.pages + p.domain.bank) * 4096 + 0x58) & 0xc00001fe;   // the others tell the tables' format
    p.gsiError = rd(p.gsi, 0x25240);
    return p.faults ? -EFAULT : p.gsiError ? -EIO : 0;
}

// ---- the rings: event ring i completes ring i ----
uint32_t channelAt(const Ring &r) {return 0x14000 + r.channel * 0x80u;}
uint32_t eventAt(unsigned i) {return 0x1c000 + i * 0x80u;}
uint32_t transfer(unsigned i, uint32_t n) {return i * 0x2000 + 16 * (n % kRing);}       // in the block of memory
uint32_t completion(unsigned i, uint32_t n) {return transfer(i, n) + 0x1000;}
int gsiCommand(uint32_t reg, uint32_t opcode, uint32_t id, uint32_t context, uint32_t state) {
    wr(gIpa->gsi, reg, opcode << 24 | id);
    for (unsigned i = 0; i < 500; ++i) {
        if ((rd(gIpa->gsi, context) >> 20 & 15) == state) return 0;
        IOSleep(1);
    }
    return -ETIMEDOUT;
}
int startChannel(unsigned i) {return gsiCommand(0x25008, 1, gIpa->ring[i].channel, channelAt(gIpa->ring[i]), 2);}
void push(unsigned i) {   // the transfers up to ring.made are the GSI's
    const Ring &r = gIpa->ring[i];
    wr(gIpa->gsi, 0x24000 + r.channel * 8u, kIova + transfer(i, r.made));
}
int rings() {
    Ipa &p = *gIpa;
    const Ring made[Rings] = {{6, kPipeCommand, 1, 0, 0}, {7, kPipeDefault, 0, 0, 0}, {5, kPipeOut, 1, 0, 0}, {9, kPipeIn, 0, 0, 0}};
    static const uint8_t tlvs[Rings] = {20, 9, 25, 9};
    for (unsigned i = 0; i < 200 && !(rd(p.gsi, 0x25000) & 1); ++i) IOSleep(1);
    if (!(rd(p.gsi, 0x25000) & 1)) return -ENODEV;   // the firmware does not run
    if ((rd(p.gsi, 0x25040) & 0xff) < 10 || (rd(p.gsi, 0x25050) & 0xff) < Rings) return -ENOTSUP;
    wr(p.gsi, 0x25088, 0);   // no interrupts
    wr(p.gsi, 0x25240, 0);
    for (unsigned i = 0; i < Rings; ++i) {
        const Ring &r = p.ring[i] = made[i];
        const uint32_t event = eventAt(i), channel = channelAt(r);
        if ((rd(p.gsi, event) | rd(p.gsi, channel)) >> 20 & 15) return -EBUSY;
        int rc = gsiCommand(0x25010, 0, i, event, 1);
        if (rc) return rc;
        wr(p.gsi, event, 0x10000082);          // GPI, interrupt type, 16-byte elements
        wr(p.gsi, event + 4, kRing * 16);
        wr(p.gsi, event + 8, kIova + completion(i, 0));
        wr(p.gsi, event + 0xc, 0);
        wr(p.gsi, event + 0x20, 1u << 16 | 32);
        for (uint32_t at = 0x24; at <= 0x34; at += 4) wr(p.gsi, event + at, 0);
        wr(p.gsi, 0x24800 + i * 8 + 4, 0);
        wr(p.gsi, 0x24800 + i * 8, kIova + completion(i, kRing - 1));
        if ((rc = gsiCommand(0x25008, 0, r.channel, channel, 1))) return rc;
        wr(p.gsi, channel, 0x10000002 | (uint32_t)r.out << 7);
        wr(p.gsi, channel + 4, i << 24 | kRing * 16);
        wr(p.gsi, channel + 8, kIova + transfer(i, 0));
        wr(p.gsi, channel + 0xc, 0);
        wr(p.gsi, channel + 0x48, 1u << 24 | (i == Command ? 15 : 1u << 10));
        wr(p.gsi, channel + 0x4c, 0);
        wr(p.gsi, channel + 0x50, 0);
        wr(p.gsi, channel + 0x54, tlvs[i] * 16u << 16);
        wr(p.gsi, channel + 0x58, 32u << 16 | (rd(p.gsi, channel + 0x58) & 0xffff));
        wr(p.gsi, 0x24000 + r.channel * 8u + 4, 0);
    }
    return trouble();
}
// The next completion of ring i: its length, or -1 when there is none, -2 for a transfer that failed.
int completed(unsigned i) {
    Ipa &p = *gIpa;
    Ring &r = p.ring[i];
    if (r.done == r.made) return -1;
    const uint32_t at = rd(p.gsi, eventAt(i) + 0x10), first = kIova + completion(i, 0);   // may be anything before the first one
    if (at < first || at >= first + kRing * 16 || at == kIova + completion(i, r.done)) return -1;
    uint32_t *event = reinterpret_cast<uint32_t *>(p.va + completion(i, r.done));
    clean(event, 16);
    const bool good = event[0] == kIova + transfer(i, r.done) && event[2] >> 24 == 2 && event[3] >> 24 == r.channel;
    const int length = event[2] & 0xffff;
    wr(p.gsi, 0x24800 + i * 8, kIova + completion(i, r.done));
    r.done++;
    return good ? length : -2;
}

// ---- the IPA's settings and its tables ----
struct Setting {uint32_t at, value;};
void settle(uint32_t base, const Setting *s, unsigned count) {   // what does not read back as written is for the log: not every bit exists
    for (unsigned i = 0; i < count; ++i) {
        wr(gIpa->reg, base + s[i].at, s[i].value);
        const uint32_t read = rd(gIpa->reg, base + s[i].at);
        if (read != s[i].value && !gIpa->differs++) {gIpa->differsAt = base + s[i].at; gIpa->differsRead = read;}
    }
}
#define SETTLE(base, list) settle(base, list, sizeof list / sizeof list[0])
uint32_t pipeAt(unsigned pipe) {return 0x1000 + pipe * 0x80u;}
constexpr uint32_t limits(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {return a | b << 8 | c << 16 | d << 24;}   // two groups: least, most
int settings() {
    Ipa &p = *gIpa;
    p.flavor = rd(p.reg, 0);
    p.shared = rd(p.reg, 0x40);
    if ((p.shared & 0xffff) * 8 < kSramBytes || p.shared >> 16) return -ENOTSUP;   // its memory starts at 0: no offset in the messages
    static const uint16_t guarded[] = {FilterV4Hash, FilterV4, FilterV6Hash, FilterV6, RouteV4Hash, RouteV4, RouteV6Hash, RouteV6, kModemHeader, kContexts,
                                       0x1868, kModemPart, 0x3ee8};
    for (uint32_t at : guarded) {wr(p.reg, kSram + at - 8, 0xdeadbeef); wr(p.reg, kSram + at - 4, 0xdeadbeef);}
    wr(p.reg, 0x2c, (rd(p.reg, 0x2c) & ~(1u << 17)) | 3u << 7);
    wr(p.reg, 0x4b0, 0);
    static const Setting common[] = {
        {0x54, 13}, {0x58, 13},                                       // reads and writes in flight
        {0x4ac, 14 | 1u << 7 | 14u << 8 | 24u << 16}, {0x4b4, 3 | 4u << 3 | 5u << 6 | 5u << 9}, {0x4b0, 191}, {0x4b0, 191 | 1u << 31},   // its clocks
        {0x4a8, 256},
        {0x38, kPipeDefault | (uint32_t)kPipeDefault << 8 | 1u << 27},
        // the limits of the resource groups: up and down, then the low-latency one, by kind
        {0x500, limits(1, 7, 1, 7)}, {0x504, limits(0, 5, 0, 0)}, {0x520, limits(8, 8, 8, 8)}, {0x524, limits(8, 8, 0, 0)},
        {0x540, limits(10, 10, 12, 12)}, {0x544, limits(12, 12, 0, 0)}, {0x560, limits(0, 63, 0, 63)}, {0x564, limits(0, 63, 0, 0)},
        {0x580, limits(15, 15, 15, 15)}, {0x584, limits(12, 12, 0, 0)},
        {0x600, limits(3, 3, 3, 3)}, {0x604, limits(0, 0, 23, 23)}, {0x620, limits(1, 2, 1, 2)}, {0x624, 0}, {0x640, limits(1, 63, 1, 63)}, {0x644, 0}};
    SETTLE(0, common);
    static const Setting command[] = {{8, 0}, {12, 0}, {16, 0}, {20, 0}, {32, 3 | (uint32_t)kPipeDefault << 4}, {36, 0}, {52, 0}, {56, 0}, {60, 0}, {64, 0}};
    SETTLE(pipeAt(kPipeCommand), command);
    static const Setting drop[] = {{0x30, 0}, {0x2c, 1}};   // nobody reads the default destination: it must not hold the others up
    SETTLE(pipeAt(kPipeDefault), drop);
    return startChannel(Command);
}
// One immediate command, waited for.
int command(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    Ipa &p = *gIpa;
    Ring &r = p.ring[Command];
    const uint32_t at = kPayload + 32 * (r.made % 128);
    const uint64_t words[4] = {a, b, c, 0};
    memcpy(p.va + at, words, sizeof words);
    clean(p.va + at, sizeof words);
    const uint32_t tre[4] = {kIova + at, 0, opcode, 0x30600};
    memcpy(p.va + transfer(Command, r.made), tre, sizeof tre);
    clean(p.va + transfer(Command, r.made), sizeof tre);
    r.made++;
    push(Command);
    for (unsigned i = 0; i < 500; ++i) {
        const int n = completed(Command);
        if (n >= 0) return trouble();
        if (n == -2) return -EPROTO;
        if (const int rc = trouble()) return rc;
        IOSleep(1);
    }
    return -ETIMEDOUT;
}
int zero(uint32_t at, uint32_t bytes) {return command(19, (uint64_t)at << 32 | bytes << 16, kIova + kZero, 0);}
int table(uint32_t opcode, uint32_t image, uint32_t hash, uint32_t plain, uint64_t bytes) {
    const int rc = command(opcode, kIova + image, bytes | (uint64_t)hash << 12 | bytes << 28 | (uint64_t)plain << 40, kIova + image);
    if (rc) return rc;
    for (uint32_t i = 0; i < bytes; i += 4) {
        const uint32_t want = *reinterpret_cast<uint32_t *>(gIpa->va + image + i);
        if (sram(hash + i) != want || sram(plain + i) != want) {gIpa->initError = plain + i; return -EIO;}
    }
    return 0;
}
int tables() {
    Ipa &p = *gIpa;
    // Every rule list is the empty one: the zeros.
    uint64_t *routes = reinterpret_cast<uint64_t *>(p.va + kRoutes), *filters = reinterpret_cast<uint64_t *>(p.va + kFilters);
    for (unsigned i = 0; i < kRouteCount; ++i) routes[i] = kIova + kZero;
    filters[0] = kFilterEntries;
    for (unsigned i = 1; i < kFilterCount; ++i) filters[i] = kIova + kZero;
    clean(p.va + kRoutes, 0x200);
    int rc = command(12, 0, 0, 0);   // writes no bit of any register: the first sign of life
    if (!rc) rc = command(9, kIova + kZero, kModemHeader << 12 | kHeaders, 0);
    if (!rc) rc = zero(kContexts, kContextBytes);
    if (rc) return rc;
    wr(p.reg, 0x478, kContexts);
    if (!(rc = zero(kModemPart, kModemPartBytes)) && !(rc = table(7, kRoutes, RouteV4Hash, RouteV4, kRouteCount * 8)) &&
        !(rc = table(8, kRoutes, RouteV6Hash, RouteV6, kRouteCount * 8)) && !(rc = table(3, kFilters, FilterV4Hash, FilterV4, kFilterCount * 8)))
        rc = table(4, kFilters, FilterV6Hash, FilterV6, kFilterCount * 8);
    return rc;
}

// ---- the talk with the modem ----
void sendInit() {
    Ipa &p = *gIpa;
    uint8_t out[200];
    struct ci_buf b = {out, sizeof out, 0, 0};
    const uint32_t last = kModemRoutes - 1, item = (uint32_t)kSmem + p.smemAt;
    ci_header(&b, CI_QMI_REQUEST, (uint16_t)++p.tries, CI_INIT_DRIVER);
    ci_tlv_u32(&b, 0x10, CI_PLATFORM_MSM_ANDROID);
    ci_tlv_pair(&b, 0x11, kModemHeader, kModemHeader + kModemHeaderBytes - 1);
    ci_tlv_pair(&b, 0x12, RouteV4, last);
    ci_tlv_pair(&b, 0x13, RouteV6, last);
    ci_tlv_u32(&b, 0x14, FilterV4);
    ci_tlv_u32(&b, 0x15, FilterV6);
    ci_tlv_pair(&b, 0x16, kModemPart, kModemPartBytes);
    ci_tlv_u32(&b, 0x17, kPipeIn);
    ci_tlv_pair(&b, 0x19, kContexts, kContexts + kModemContexts - 1);
    ci_tlv_pair(&b, 0x1b, RouteV4Hash, last);
    ci_tlv_pair(&b, 0x1c, RouteV6Hash, last);
    ci_tlv_u32(&b, 0x1d, FilterV4Hash);
    ci_tlv_u32(&b, 0x1e, FilterV6Hash);
    ci_tlv_u32(&b, 0x1f, 0x1868);   // statistics: of the quota, of dropped packets, of the rules (the modem's part: 128 to 179)
    ci_tlv_u32(&b, 0x20, 0x60);
    ci_tlv_u32(&b, 0x21, 0x2870);
    ci_tlv_u32(&b, 0x22, 0x20);
    ci_u8(&b, 0x23); ci_u16(&b, 10); ci_u32(&b, 0x1cd0); ci_u32(&b, 52 * 16); ci_u8(&b, 128); ci_u8(&b, 179);
    ci_tlv_pair(&b, 0x24, 0, kItemBytes);
    ci_tlv_pair(&b, 0x25, item, 2048);
    const size_t n = ci_finish(&b);
    p.asked = now();
    if (n) p.send(kModemIpaClient, p.node, p.port, out, (uint32_t)n);
}
void finishTalk() {
    Ipa &p = *gIpa;
    uint8_t out[16];
    if (ci_ready_step(&p.talk).send_init_complete && p.subscriber)
        if (const size_t n = ci_init_complete_ind(out, sizeof out, 1)) {
            p.send(kModemIpaHost, p.node, p.subscriber, out, (uint32_t)n);
            ci_indication_sent(&p.talk);
            (void)ci_ready_step(&p.talk);
        }
    if (p.talk.modem_started && p.stage == StInitDone) p.stage = StComplete;
}
// The rules for packets to the modem. The modem writes them itself on this phone (stock device tree: qcom,modem-cfg-emb-pipe-flt; Linux does
// nothing either); where it left the list empty and asked for rules, they are put in as asked. Entry 1 of each table is pipe 2.
constexpr uint32_t kOutLists[4] = {FilterV4 + 8, FilterV4Hash + 8, FilterV6 + 8, FilterV6Hash + 8};
bool listsEmpty() {
    for (uint32_t at : kOutLists) if (sram(at) != kIova + kZero || sram(at + 4)) return false;
    return true;
}
int publish() {
    Ipa &p = *gIpa;
    unsigned used[4] = {};
    if (marble_ipa_rule_tables(&p.filters, p.va + kRules, 0x4000, used)) return -EINVAL;
    clean(p.va + kRules, 0x4000);
    int rc = command(12, 16ull << 32 | 0x404u << 16, 16, 0);   // the filter cache
    for (unsigned i = 0; !rc && i < 4; ++i) {
        uint64_t *pointer = reinterpret_cast<uint64_t *>(p.va + kPointers) + i;
        *pointer = kIova + (used[i] ? kRules + 4096 * i : kZero);
        clean(pointer, 8);
        rc = command(19, (uint64_t)kOutLists[i] << 32 | 8u << 16, kIova + kPointers + 8 * i, 0);
        if (!rc && sram(kOutLists[i]) != (uint32_t)*pointer) rc = -EIO;
    }
    return rc;
}
void rules() {
    Ipa &p = *gIpa;
    if (p.published[1] || !p.filters.count) return;
    p.published[0] = p.published[1] = 1;
    if (!listsEmpty()) {p.published[11] = 1; return;}   // the modem's own
    p.published[2] = publish();
    if (p.published[2]) {IOLog("modem data: rules refused: %d\n", p.published[2]); return;}
    p.published[8] = 5;
    p.published[9] = 4;
    p.published[10] = (int32_t)p.filters.generation;
    uint8_t out[27 + 4 * MarbleRuleMax];
    if (const size_t n = marble_ipa_notify(&p.filters, p.published, out, sizeof out)) {
        p.notified = 1;
        p.send(kModemIpaClient, p.node, p.port, out, (uint32_t)n);
    }
}

// ---- packets ----
void offer() {   // empty buffers for the modem's packets
    Ipa &p = *gIpa;
    Ring &r = p.ring[In];
    const uint32_t before = r.made;
    while (r.made - r.done < kIns) {
        const uint32_t at = kIn + kInBytes * (r.made % kIns);
        clean(p.va + at, kInBytes);
        const uint32_t tre[4] = {kIova + at, 0, kInBytes, 0x20700};
        memcpy(p.va + transfer(In, r.made), tre, sizeof tre);
        clean(p.va + transfer(In, r.made), sizeof tre);
        r.made++;
    }
    if (r.made != before) push(In);
}
int openPackets() {
    // To the modem: a 4-byte QMAP header whose metadata is the first word, two passes. From it: the header's network number and length, no
    // aggregation, dropped after 31 ms without a buffer.
    static const Setting out[] = {{8, 0}, {12, 0}, {16, 0x44}, {20, 1}, {32, 0}, {36, 0}, {52, 0}, {56, 0}, {60, 4}, {64, 0}};
    static const Setting in[] = {{8, 0}, {16, 0x2800c4}, {20, 0xb}, {24, 0xff000000}, {36, 0}, {56, 1}, {64, 0}, {0x2c, 0}, {0x30, 1u << 8 | 31}, {0x2c, 1}, {0x2c, 1}};
    SETTLE(pipeAt(kPipeOut), out);
    SETTLE(pipeAt(kPipeIn), in);
    int rc = startChannel(In);
    if (!rc) rc = startChannel(Out);
    if (!rc) rc = trouble();
    if (!rc) offer();
    return rc;
}
bool spent() {return gIpa->most && gIpa->used >= gIpa->most;}
// One buffer from the modem: QMAP frames (flags and padding, network, length big endian), each with one IP packet.
void received(const uint8_t *data, uint32_t length) {
    Ipa &p = *gIpa;
    while (length >= 4) {
        const uint32_t size = (uint32_t)data[2] << 8 | data[3], pad = data[0] & 0x3f;
        if (!size) return;
        if (size > length - 4 || pad >= size) {p.inBad++; return;}
        const uint32_t bytes = size - pad, version = data[4] >> 4;
        p.used += bytes;
        if (spent()) p.inLate++;
        else if (data[0] & 0x80 || !data[1] || data[1] > 4 || bytes > 1500 || (version != 4 && version != 6)) p.inBad++;
        else if (gReceive) {
            gReceive(data[1], data + 4, bytes, version);
            p.in++;
            p.inBytes += bytes;
        }
        data += 4 + size;
        length -= 4 + size;
    }
}
void movePackets() {
    Ipa &p = *gIpa;
    const uint32_t t = now();
    int n;
    for (unsigned i = 0; i < kIns && (n = completed(In)) != -1; ++i) {
        const uint8_t *data = p.va + kIn + kInBytes * ((p.ring[In].done - 1) % kIns);
        if (n < 0 || n > (int)kInBytes) {p.inBad++; continue;}
        clean(data, (size_t)n);
        received(data, (uint32_t)n);
        p.busyUntil = t + 200;
    }
    offer();
    while ((n = completed(Out)) != -1) p.sentAt = t;
    if (p.ring[Out].made == p.ring[Out].done) p.sentAt = t;
    int rc = 0;
    if (t - p.checkedAt >= 1000) {p.checkedAt = t; rc = trouble();}
    if (!rc && t - p.sentAt > 3000) rc = -ETIMEDOUT;
    if (rc) fail(StOpen, rc);
}
bool isOpen() {return gIpa && gIpa->stage == StOpen;}
}  // namespace

// ---- what the bridge calls ----
extern "C" void coachz_modem_data_receiver(void (*receive)(uint32_t, const uint8_t *, uint32_t, uint32_t)) {gReceive = receive;}
extern "C" void xigua_baseband_tx_kick(void) {if (isOpen()) R::wakeWpss();}
extern "C" unsigned xigua_baseband_tx_capacity(void) {   // never more than a batch: the bridge has room for no more
    if (!isOpen()) return 0;
    const uint32_t room = kOuts - (gIpa->ring[Out].made - gIpa->ring[Out].done);
    return room < XiguaBasebandTxBatch ? room : XiguaBasebandTxBatch;
}
extern "C" int xigua_baseband_tx_batch(uint32_t network, const XiguaBasebandTxPacket *packets, unsigned count) {
    if (!isOpen()) return ENETDOWN;
    Ipa &p = *gIpa;
    Ring &r = p.ring[Out];
    if (!network || network > 4 || count > XiguaBasebandTxBatch) return EINVAL;
    if (count > xigua_baseband_tx_capacity()) return EBUSY;
    uint32_t sum = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!packets[i].bytes || packets[i].bytes > 1500) {p.outRefused++; return EMSGSIZE;}
        sum += packets[i].bytes;
    }
    if (p.most && p.used + sum > p.most) {p.used = p.most; p.outRefused += count; return ENETDOWN;}   // the end, in both directions
    p.used += sum;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t at = kOut + kOutBytes * (r.made % kOuts), bytes = packets[i].bytes;
        const uint8_t header[4] = {0, (uint8_t)network, (uint8_t)(bytes >> 8), (uint8_t)bytes};
        memcpy(p.va + at, header, 4);
        memcpy(p.va + at + 4, packets[i].ip, bytes);
        clean(p.va + at, bytes + 4);
        const uint32_t tre[4] = {kIova + at, 0, bytes + 4, 0x20600};
        memcpy(p.va + transfer(Out, r.made), tre, sizeof tre);
        clean(p.va + transfer(Out, r.made), sizeof tre);
        r.made++;
        p.out++;
        p.outBytes += bytes;
    }
    push(Out);
    p.busyUntil = now() + 200;
    if (count == XiguaBasebandTxBatch) R::wakeWpss();   // there may be more
    return 0;
}
extern "C" int coachz_modem_data_send(uint32_t network, const uint8_t *ip, uint32_t bytes) {
    const XiguaBasebandTxPacket packet = {ip, bytes};
    return xigua_baseband_tx_batch(network, &packet, 1);
}

// ---- the modem's thread ----
unsigned modem_ipa_level() {return gIpa && gIpa->stage > 0 ? gIpa->level : 0;}
bool modem_ipa_sessions() {return isOpen() && gIpa->level >= 2 && !spent();}
bool modem_ipa_busy() {return isOpen() && (int32_t)(now() - gIpa->busyUntil) < 0;}
void modem_ipa_start(const QcomSmemPartition &part, ModemIpaSend send) {
    unsigned level = 0, most = 20;
    PE_parse_boot_argn("modem-data", &level, sizeof level);
    PE_parse_boot_argn("modem-data-mb", &most, sizeof most);
    if (!level || gIpa) return;
    gIpa = IOMallocType(Ipa);
    Ipa &p = *gIpa;
    p.level = level;
    p.most = (uint64_t)most << 20;
    p.send = send;
    ci_setup(&p.talk);
    int rc = R::voteIpaClock();   // without it a look at its registers would hang the phone
    if (rc) {fail(StClock, rc); return;}
    p.stage = StClock;
    if ((rc = R::pasBoot("modem:ipa_fws", kPas, kFirmware, kFirmwareBytes, &p.kib, &p.scm, kMetadata))) {fail(StFirmware, rc); return;}
    p.stage = StFirmware;
    if (!mapWindow(p.reg, kRegisters, kSram + kSramBytes) || !mapWindow(p.gsi, kGsi, kGsiBytes) || !mapWindow(p.smmu, SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE))
        rc = -ENOMEM;
    if (!rc) rc = memory(part);
    if (rc) {fail(StMemory, rc); return;}
    p.stage = StMemory;
    if ((rc = domain())) {fail(StDomain, rc); return;}
    p.stage = StDomain;
    if ((rc = rings())) {fail(StRings, rc); return;}
    p.stage = StRings;
    if ((rc = settings())) {fail(StSettings, rc); return;}
    p.stage = StSettings;
    if ((rc = tables())) {fail(StTables, rc); return;}
    p.stage = StTables;
    IOLog("modem data: the IPA is up (%x %x)\n", p.flavor, p.shared);
}
void modem_ipa_host(uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    if (!modem_ipa_level()) return;
    Ipa &p = *gIpa;
    struct ci_msg m = {};
    if (!ci_parse(data, length, &m) || m.type != CI_QMI_REQUEST) return;
    p.requests++;
    p.lastRequest = m.id;
    uint8_t out[18 + 4 * MarbleRuleMax];
    size_t n = 0;
    uint16_t size = 0;
    if (m.id == CI_INDICATION_REGISTER) {
        p.subscriber = port;
        n = ci_success_rsp(out, sizeof out, m.txn, m.id);
    } else if (m.id == CI_DRIVER_INIT_COMPLETE) {
        const uint8_t *status = ci_find(&m, 1, &size);
        p.uc = status && size == 1 ? status[0] + 1u : 0;
        n = ci_success_rsp(out, sizeof out, m.txn, m.id);
    } else if (m.id == 0x23) {   // rules for packets to the modem
        MarbleFilterCache &f = p.filters;
        if (p.published[1] || marble_stage_filters(&f, &m)) {p.unknown++; return;}
        n = marble_filter_reply(&f, m.txn, out, sizeof out);
    } else if (m.id == 0x27) {
        MarbleIpaConfig config;
        if (marble_ipa_config(&m, &config)) {p.unknown++; return;}
        p.configs++;
        n = ci_success_rsp(out, sizeof out, m.txn, m.id);
    } else {p.unknown++; return;}
    if (!n) return;
    p.send(kModemIpaHost, node, port, out, (uint32_t)n);
    if (m.id == CI_INDICATION_REGISTER) ci_on_indication_register_answered(&p.talk);
    else if (m.id == CI_DRIVER_INIT_COMPLETE && p.uc == 2) ci_on_driver_init_complete_answered(&p.talk);
    finishTalk();
}
void modem_ipa_client(uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    if (!modem_ipa_level() || node != gIpa->node || port != gIpa->port) return;
    Ipa &p = *gIpa;
    struct ci_msg m = {};
    struct ci_init_driver_rsp answer = {};
    if (p.notified == 1) {
        const int rc = marble_ipa_notify_reply(data, length);
        if (rc != -2) {p.notified = rc ? -1 : 2; return;}
    }
    if (p.stage != StInitSent || !ci_parse(data, length, &m) || !ci_init_driver_rsp_parse(&m, &answer)) return;
    if (!answer.ok) {fail(StInitDone, -(int)answer.error); return;}
    p.stage = StInitDone;
    ci_on_init_driver_success(&p.talk);
    finishTalk();
}
void modem_ipa_poll(const ModemServices *services, uint32_t node) {
    if (!modem_ipa_level()) return;
    Ipa &p = *gIpa;
    if (p.stage == StTables) {
        for (uint32_t i = 0; i < services->count; ++i)
            if (ci_is_modem_service(services->service[i].service, services->service[i].instance)) p.port = services->service[i].port;
        if (!p.port) return;
        p.node = node;
        p.stage = StInitSent;
        sendInit();
    } else if (p.stage == StInitSent) {
        if (now() - p.asked >= 5000 && p.tries < 5) sendInit();
    } else if (p.stage == StComplete) {
        rules();
        // The bridge agrees on the port and the format now; packets follow.
        native_xigua_data[0] = 1;
        if (!native_xigua_data[11]) return;
        if (const int rc = openPackets()) {fail(StOpen, rc); return;}
        p.checkedAt = p.sentAt = now();
        p.stage = StOpen;
        IOLog("modem data: open\n");
    } else if (p.stage == StOpen) movePackets();
}
int modem_ipa_row(unsigned index, char *out, size_t cap) {
    const Ipa *p = __atomic_load_n(&gIpa, __ATOMIC_ACQUIRE);
    if (!p) return 0;
    if (index == 0)
        return snprintf(out, cap, "[modem] data %u st=%d err=%d at %x | fw=%dK scm=%d ipa %x %x bank %u asid %u smem %x fault %x gsi %x | init tries %u uc %u asked %u "
                        "(last %x, not known %u, config %u) subscriber %d complete %d | settings that read otherwise %u (%x: %x)", p->level, p->stage, p->error, p->initError, p->kib, p->scm, p->flavor, p->shared,
                        p->domain.bank, p->domain.asid, p->smemAt, p->faults, p->gsiError, p->tries, p->uc, p->requests, p->lastRequest, p->unknown, p->configs,
                        p->subscriber != 0, p->talk.indication_sent, p->differs, p->differsAt, p->differsRead);
    if (index == 1) {
        const bool up = p->stage >= StTables;
        const volatile uint32_t *d = native_xigua_data;
        return snprintf(out, cap, "[modem] data rules %u gen %u put in %d/%d theirs %d notice %d lists %x %x %x %x | port step %u dpm %u wda %u/%u ready %u/%u "
                        "format %u %u %u %u %u %u %u | in %u (%llu) bad %u late %u out %u (%llu) refused %u waiting %u used %llu of %llu",
                        p->filters.count, p->filters.generation, p->published[1], p->published[2], p->published[11], p->notified,
                        up ? sram(kOutLists[0]) : 0, up ? sram(kOutLists[1]) : 0, up ? sram(kOutLists[2]) : 0, up ? sram(kOutLists[3]) : 0,
                        d[1], d[2], d[3], d[9], d[10], d[11], d[13], d[14], d[15], d[16], d[17], d[18], d[19], p->in, p->inBytes, p->inBad, p->inLate, p->out, p->outBytes,
                        p->outRefused, p->ring[Out].made - p->ring[Out].done, p->used, p->most);
    }
    return 0;
}
