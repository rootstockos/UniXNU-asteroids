// SPDX-License-Identifier: MIT
// ModemIpa.cpp against pretended hardware: the GSI's rings, the IPA's commands and its memory, the SMMU (it walks the tables the driver made),
// the cache, and the modem's half of the talk. Each case is a process of its own, since the driver starts once. What it cannot show: whether
// the real registers are where Linux's data for IPA 5.2 says, and what the real modem asks for.
#include <cstdarg>
#include <deque>
#include <functional>
#include <random>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include "modem_ipa_host.h"
#include "AsteroidsRemote.h"
#include "ModemIpa.h"
#include "Sm8550AppsSmmu.h"
#include "XiguaBasebandTx.h"
extern "C" {
extern volatile uint32_t native_xigua_data[24];
volatile uint32_t native_xigua_data[24];
void coachz_modem_data_receiver(void (*)(uint32_t, const uint8_t *, uint32_t, uint32_t));
bool sm8550_apps_smmu_lock(void) {return true;}
void sm8550_apps_smmu_unlock(void) {}
}
using Bytes = std::vector<uint8_t>;
static int failed;
static const char *current = "";
#define CHECK(x) do {if (!(x)) {if (++failed < 12) printf("modem ipa: %s: FAILED line %d: %s\n", current, __LINE__, #x);}} while (0)

// ---- the case ----
static struct {
    unsigned level = 2, mb = 0;
    bool slow, clockRefused, firmwareRefused, firmwareOff, commandsLost, initRefused, askRules, stuck, wild;
    unsigned initSilent;
} is;
static uint64_t time_ns = 1000000000;
static std::deque<std::function<void()>> later;   // the slow hardware's work
static void act(std::function<void()> f) {if (is.slow) later.push_back(f); else f();}

// ---- the kernel ----
void IOLog(const char *, ...) {}
void IOSleep(unsigned ms) {
    time_ns += ms * 1000000ull;
    for (size_t n = later.size(); n--;) {auto f = later.front(); later.pop_front(); f();}
}
void clock_get_uptime(uint64_t *t) {*t = time_ns;}
void *hostAllocate(size_t n) {return calloc(1, n);}
bool PE_parse_boot_argn(const char *name, void *value, size_t) {
    if (!strcmp(name, "modem-data") && is.level) {*(unsigned *)value = is.level; return true;}
    if (!strcmp(name, "modem-data-mb") && is.mb) {*(unsigned *)value = is.mb; return true;}
    return false;
}

// ---- the memory, and the cache before it ----
constexpr uint64_t kPhysical = 0x880000000, kSmemBase = 0x81d00000, kImemBase = 0x14683000;
constexpr size_t kLine = 64, kItemAt = 0x3a10;
static uint8_t *cpu, *dram, *synced, *smem;
static size_t memoryBytes;
static uint8_t imem[0x2000];
void clean(const volatile void *start, size_t length) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(cpu), a = reinterpret_cast<uintptr_t>(start);
    if (a < base || a + length > base + memoryBytes) {CHECK(!"clean outside of the memory"); return;}
    for (size_t at = (a - base) & ~(kLine - 1); at < a - base + length; at += kLine) {
        if (memcmp(cpu + at, synced + at, kLine)) memcpy(dram + at, cpu + at, kLine);   // written: goes out, over whatever a device put there
        else memcpy(cpu + at, dram + at, kLine);
        memcpy(synced + at, cpu + at, kLine);
    }
}
IOBufferMemoryDescriptor *IOBufferMemoryDescriptor::inTaskWithPhysicalMask(void *, IOOptionBits, size_t size, uint64_t mask) {
    CHECK(!(size & 4095) && (kPhysical | (size - 1)) <= (mask | 4095));
    memoryBytes = size;
    for (uint8_t **p : {&cpu, &dram, &synced}) {
        CHECK(!posix_memalign((void **)p, 16384, size));
        memset(*p, 0x5a, size);
    }
    static IOBufferMemoryDescriptor one;
    return &one;
}
void *IOBufferMemoryDescriptor::getBytesNoCopy() {return cpu;}
uint64_t IOBufferMemoryDescriptor::getPhysicalSegment(uint64_t at, IOByteCount *length, IOOptionBits) {*length = memoryBytes - at; return kPhysical + at;}

// ---- the windows ----
static uint8_t reg[0x15000], gsi[0xfc000], smmu[SM8550_APPS_SMMU_SIZE];
static unsigned touched;
IODeviceMemory *IODeviceMemory::withRange(uint64_t base, uint64_t size) {
    static IODeviceMemory r{{reg}}, g{{gsi}}, s{{smmu}};
    if (base == 0x03f40000 && size == sizeof reg) return &r;
    if (base == 0x03e04000 && size == sizeof gsi) return &g;
    if (base == SM8550_APPS_SMMU_BASE && size == sizeof smmu) return &s;
    CHECK(!"a window of another place");
    return nullptr;
}
static uint32_t get(const uint8_t *w, size_t at) {uint32_t v; memcpy(&v, w + at, 4); return v;}
static uint64_t get64(const uint8_t *w, size_t at) {uint64_t v; memcpy(&v, w + at, 8); return v;}
static void put(uint8_t *w, size_t at, uint32_t v) {memcpy(w + at, &v, 4);}
static uint32_t bits(uint32_t v, unsigned high, unsigned low) {return v >> low & (uint32_t)((1ull << (high - low + 1)) - 1);}
constexpr uint32_t kSram = 0x10000;

// ---- the SMMU ----
constexpr unsigned kPages = 128, kStreamSlots = 96, kBanks = 64;
static uint8_t *physical(uint64_t pa, size_t n) {
    if (pa >= kPhysical && pa + n <= kPhysical + memoryBytes) return dram + (pa - kPhysical);
    if (pa >= kSmemBase && pa + n <= kSmemBase + 0x200000) return smem + (pa - kSmemBase);
    if (pa >= kImemBase && pa + n <= kImemBase + sizeof imem) return imem + (pa - kImemBase);
    return nullptr;
}
static unsigned faultCount;
static size_t boundBank() {
    for (unsigned i = 0; i < kStreamSlots; ++i) {
        const uint32_t smr = get(smmu, 0x800 + 4 * i);
        if (smr >> 31 && !((smr ^ 0x4a0) & 0x7fff & ~(smr >> 16 & 0x7fff))) return get(smmu, 0xc00 + 4 * i) & 255;
    }
    return 0;
}
// An address of the IPA: where it is in the memory, or null and a fault.
static uint8_t *seen(uint64_t va, size_t n, bool write) {
    const size_t bank = boundBank(), cb = (kPages + bank) * 4096;
    if (bank && get(smmu, cb) & 1 && va >> 32 == 0 && (va & 4095) + n <= 4096) {
        uint64_t table = get64(smmu, cb + 0x20) & 0xfffffffff000;
        CHECK((get(smmu, cb + 0x30) & 63) == 32);   // 32 bits: three levels
        for (int level = 1; level < 4; ++level) {
            const uint8_t *entry = physical(table + 8 * (va >> (39 - 9 * level) & 511), 8);
            const uint64_t d = entry ? get64(entry, 0) : 0;
            if ((d & 3) != 3) break;
            if (level < 3) {table = d & 0xfffffffff000; continue;}
            if (write && d >> 7 & 1) break;
            if (uint8_t *p = physical((d & 0xfffffffff000) + (va & 4095), n)) return p;
        }
    }
    ++faultCount;
    put(smmu, cb + 0x58, 0x402);
    return nullptr;
}
static Bytes fetch(uint64_t va, size_t n) {
    Bytes b;
    while (b.size() < n) {
        const size_t part = std::min(n - b.size(), (size_t)(4096 - (va + b.size()) % 4096));
        const uint8_t *p = seen(va + b.size(), part, false);
        if (!p) return Bytes(n);
        b.insert(b.end(), p, p + part);
    }
    return b;
}

// ---- the IPA's commands ----
static unsigned commandsDone;
static void toSram(uint32_t at, const Bytes &b) {
    if (at + b.size() > 0x5000 || at % 8) {CHECK(!"outside of the IPA's memory"); return;}
    memcpy(reg + kSram + at, b.data(), b.size());
}
static void immediate(unsigned opcode, const Bytes &p) {
    const uint64_t a = get64(p.data(), 0), b = get64(p.data(), 8), c = get64(p.data(), 16);
    ++commandsDone;
    if (opcode == 12) {   // REGISTER_WRITE: flags, offset, value, mask, how to clear the pipeline
        const uint32_t at = a >> 16 & 0xffff, value = a >> 32, mask = (uint32_t)b;
        CHECK(!mask || at == 0x404);
        if (mask) put(reg, at, (get(reg, at) & ~mask) | (value & mask));
    } else if (opcode == 9) {   // HDR_INIT_LOCAL: from, size 11:0, to 27:12
        toSram(b >> 12 & 0xffff, fetch(a, b & 0xfff));
    } else if (opcode == 19) {   // DMA_SHARED_MEM: -, size, to, flags; from
        CHECK(!(a >> 48));
        toSram(a >> 32 & 0xffff, fetch(b, a >> 16 & 0xffff));
    } else if (opcode == 3 || opcode == 4 || opcode == 7 || opcode == 8) {   // tables: hashed from, sizes and places, the others' from
        toSram(b >> 12 & 0xffff, fetch(a, b & 0xfff));
        toSram(b >> 40 & 0xffff, fetch(c, b >> 28 & 0xfff));
    } else CHECK(!"an unknown command");
}

// ---- the GSI ----
constexpr uint32_t kChannel = 0x14000, kEvent = 0x1c000;
static struct {uint32_t taken, doorbell; bool rung;} channel[10];
static struct {uint32_t made; uint32_t base, size;} event[8];
static std::vector<Bytes> toModem;   // what came out of the pipe to the modem
static void setState(uint32_t at, unsigned state) {put(gsi, at, (get(gsi, at) & ~(15u << 20)) | state << 20);}
static unsigned state(uint32_t at) {return get(gsi, at) >> 20 & 15;}
static uint32_t ringAt(unsigned c) {return get(gsi, kChannel + c * 0x80 + 8);}
static uint32_t ringSize(unsigned c) {return get(gsi, kChannel + c * 0x80 + 4) & 0xffffff;}
static void complete(unsigned c, uint32_t tre, uint32_t length) {
    const unsigned e = get(gsi, kChannel + c * 0x80 + 4) >> 24;
    CHECK(e < 8 && state(kEvent + e * 0x80) == 1);
    auto &r = event[e];
    const uint32_t size = get(gsi, kEvent + e * 0x80 + 4), base = get(gsi, kEvent + e * 0x80 + 8), last = get(gsi, 0x24800 + e * 8);
    CHECK((base + r.made * 16 % size) != last);   // no room: the driver has not said it has read them
    const uint32_t words[4] = {tre, 0, 2u << 24 | length, (uint32_t)c << 24 | 0x220000};
    if (uint8_t *p = seen(base + r.made * 16 % size, 16, true)) memcpy(p, words, 16);
    ++r.made;
    put(gsi, kEvent + e * 0x80 + 0x10, base + r.made * 16 % size);
}
static unsigned available(unsigned c) {   // transfers given and not taken
    const uint32_t size = ringSize(c);
    return channel[c].rung ? ((channel[c].doorbell - ringAt(c)) / 16 + size / 16 - channel[c].taken % (size / 16)) % (size / 16) : 0;
}
static void run(unsigned c) {
    if (state(kChannel + c * 0x80) != 2) return;
    while ((c == 5 || c == 6) && available(c)) {
        if ((c == 6 && is.commandsLost) || (c == 5 && is.stuck)) return;
        const uint32_t at = ringAt(c) + channel[c].taken++ * 16 % ringSize(c);
        const Bytes t = fetch(at, 16);
        const uint32_t from = get(t.data(), 0), size = get(t.data(), 8), flags = get(t.data(), 12);
        CHECK(!get(t.data(), 4) && (flags & 0x600) == 0x600 && !(flags & 1));
        if (c == 6) {
            CHECK(flags >> 16 == 3);
            immediate(size, fetch(from, 32));
        } else {
            CHECK(flags >> 16 == 2 && size > 4 && size <= 1504);
            toModem.push_back(fetch(from, size));
        }
        complete(c, at, c == 6 ? 0 : size);
    }
}
// A buffer of the modem's frames into the next empty one of channel 9.
static bool fromModem(const Bytes &b) {
    if (state(kChannel + 9 * 0x80) != 2 || !available(9)) return false;
    const uint32_t at = ringAt(9) + channel[9].taken++ * 16 % ringSize(9);
    const Bytes t = fetch(at, 16);
    CHECK(get(t.data(), 12) >> 16 == 2 && get(t.data(), 8) >= b.size());
    if (uint8_t *p = seen(is.wild ? 0x10000000 : get(t.data(), 0), b.size(), true)) memcpy(p, b.data(), b.size());
    complete(9, at, (uint32_t)b.size());
    return true;
}
static void eventCommand(uint32_t v) {
    const unsigned e = v & 0xff, at = kEvent + e * 0x80;
    CHECK(v >> 24 == 0 && e < 8 && state(at) == 0);
    setState(at, 1);
}
static void channelCommand(uint32_t v) {
    const unsigned c = v & 0xff, at = kChannel + c * 0x80;
    if (c >= 10) {CHECK(!"no such channel"); return;}
    if (v >> 24 == 0) {CHECK(state(at) == 0); setState(at, 1);}
    else if (v >> 24 == 1) {
        CHECK(state(at) == 1);
        const uint32_t type = get(gsi, at), e = get(gsi, at + 4) >> 24, ev = kEvent + e * 0x80;
        CHECK(bits(type, 6, 0) == 2 && type >> 24 == 16 && bits(type, 7, 7) == (c == 5 || c == 6));
        CHECK(e < 8 && state(ev) == 1 && (get(gsi, ev) & 0x7f) == 2 && get(gsi, ev) >> 24 == 16 && ringSize(c) == 4096 && get(gsi, ev + 4) == 4096);
        CHECK(!(ringAt(c) & 4095) && !(get(gsi, ev + 8) & 4095) && !get(gsi, at + 12) && !get(gsi, ev + 12) && seen(ringAt(c), 16, false));
        CHECK((get(gsi, at + 0x54) >> 16) % 16 == 0 && get(gsi, at + 0x58) >> 16 == 32);
        setState(at, 2);
        run(c);
    } else CHECK(!"an unknown command to a channel");
}

// ---- a register, read or written ----
uint32_t load32(const volatile uint8_t *at) {++touched; uint32_t v; memcpy(&v, (const void *)at, 4); return v;}
uint64_t load64(const volatile uint8_t *at) {++touched; uint64_t v; memcpy(&v, (const void *)at, 8); return v;}
void store64(volatile uint8_t *at, uint64_t v) {++touched; memcpy((void *)at, &v, 8);}
void store32(volatile uint8_t *where, uint32_t v) {
    ++touched;
    uint8_t *w = (uint8_t *)where;
    if (w >= smmu && w < smmu + sizeof smmu) {
        const size_t at = (size_t)(w - smmu);
        if (at >= kPages * 4096 && (at & 4095) == 0x58) v = (get(smmu, at) & ~v) | 0x400;   // written ones clear it; the format of the tables stays
        put(smmu, at, v);
    } else if (w >= reg && w < reg + sizeof reg) {
        const size_t at = (size_t)(w - reg);
        CHECK(!(at & 3));
        const bool pipe = at >= 0x1000 && at < 0x1000 + 32 * 0x80 && (at & 0x7f) >= 8 && (at & 0x7f) <= 0x40;
        CHECK(pipe || at >= kSram || at == 0x2c || at == 0x38 || at == 0x54 || at == 0x58 || at == 0x478 || (at >= 0x4a8 && at <= 0x4b4) || (at >= 0x500 && at < 0x648));
        put(reg, at, v);
    } else if (w >= gsi && w < gsi + sizeof gsi) {
        const size_t at = (size_t)(w - gsi);
        if (at == 0x25010) act([v] {eventCommand(v);});
        else if (at == 0x25008) act([v] {channelCommand(v);});
        else if (at >= 0x24000 && at < 0x24800) {
            const unsigned c = (unsigned)(at - 0x24000) / 8;
            put(gsi, at, v);
            if (c >= 10 || at % 8) return;
            CHECK(v >= ringAt(c) && v < ringAt(c) + ringSize(c) && !(v & 15));
            act([c, v] {channel[c].doorbell = v; channel[c].rung = true; run(c);});
        } else {
            const bool known = (at >= kChannel && at < kChannel + 10 * 0x80) || (at >= kEvent && at < kEvent + 8 * 0x80) || (at >= 0x24800 && at < 0x24840) || at == 0x25088 || at == 0x25240;
            CHECK(known);
            if ((at >= kChannel && at < kChannel + 10 * 0x80) || (at >= kEvent && at < kEvent + 8 * 0x80)) {
                const uint32_t base = at & ~0x7fu;
                CHECK(state(base) == 1);                      // allocated and not started
                if (at == base) v = (v & ~(15u << 20)) | 1u << 20;   // the state is not the driver's to write
            }
            put(gsi, at, v);
        }
    } else CHECK(!"a register of nobody");
}

// ---- the board ----
namespace asteroids_remote {
static QcomSmem region;
const QcomSmem &smem() {return region;}
int allocItem(const QcomSmemPartition &, uint16_t id, uint32_t size) {CHECK(id == 497 && size == 0xb000); return 0;}
volatile uint8_t *item(const QcomSmemPartition &, uint16_t, uint32_t *size) {*size = 0xb000; return region.base + kItemAt;}
int voteIpaClock() {return is.clockRefused ? -60 : 0;}
int pasBoot(const char *path, uint32_t pas, uint64_t base, uint64_t size, int32_t *kib, int32_t *scm, uint64_t) {
    CHECK(!strcmp(path, "modem:ipa_fws") && pas == 15 && base == 0x9ea80000 && size == 0x10000);
    *kib = 40;
    *scm = 0;
    if (is.firmwareRefused) return -1;
    if (!is.firmwareOff) later.push_back([] {put(gsi, 0x25000, 1);});   // runs a moment after
    return 0;
}
void wakeWpss() {}
}  // namespace asteroids_remote

// ---- the modem ----
constexpr uint32_t kNode = 3, kService = 77, kUser = 88;   // its IPA service, and its client of ours
struct Message {bool toHost; uint32_t port; Bytes data;};
static std::deque<Message> replies;
static unsigned inits, completes, notices;
static Bytes qmi(uint8_t type, uint16_t txn, uint16_t id, const Bytes &fields) {
    Bytes b = {type, (uint8_t)txn, (uint8_t)(txn >> 8), (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)fields.size(), (uint8_t)(fields.size() >> 8)};
    b.insert(b.end(), fields.begin(), fields.end());
    return b;
}
static const uint8_t *field(const Bytes &b, unsigned id, unsigned size) {
    for (size_t at = 7; at + 3 <= b.size(); at += 3 + (b[at + 1] | b[at + 2] << 8))
        if (b[at] == id) return (unsigned)(b[at + 1] | b[at + 2] << 8) == size && at + 3 + size <= b.size() ? &b[at + 3] : nullptr;
    return nullptr;
}
static uint32_t word(const Bytes &b, unsigned id, unsigned size, unsigned index) {
    const uint8_t *p = field(b, id, size);
    CHECK(p);
    return p ? get(p, 4 * index) : 0;
}
static bool emptyList(uint32_t at) {   // an entry of a table points to a list that ends at once
    const uint64_t to = get64(reg + kSram, at);
    return to && get64(fetch(to, 8).data(), 0) == 0;
}
// A rule for packets to the modem as the modem asks for it (173 bytes): network number (metadata) 1 goes to its route 3.
static Bytes ruleRequest(bool six) {
    Bytes r(173);
    r[0] = six;
    r[4] = 0; r[5] = 2;                       // equations: metadata
    r[143] = 1; r[144] = 0;
    r[145] = 0; r[146] = 0; r[147] = 0xff; r[148] = 0;   // mask
    r[149] = 0; r[150] = 0; r[151] = 1; r[152] = 0;      // value
    r[154] = 1; r[158] = 1; r[159] = 3;
    r[168] = six ? 0x82 : 0x81; r[169] = 0;
    return r;
}
static void lookAtInit(const Bytes &b) {
    CHECK(word(b, 0x10, 4, 0) == 3 && word(b, 0x17, 4, 0) == 18);
    const uint32_t header = word(b, 0x11, 8, 0);
    CHECK(header == 0x708 && word(b, 0x11, 8, 1) == header + 0x240 - 1);
    for (unsigned i = 0; i < 0x420; ++i) if (reg[kSram + header + i]) {CHECK(!"the headers are not clear"); break;}
    for (unsigned id : {0x12, 0x13, 0x1b, 0x1c}) {
        CHECK(word(b, id, 8, 1) == 10);
        for (unsigned i = 0; i < 19; ++i) CHECK(emptyList(word(b, id, 8, 0) + 8 * i));
    }
    for (unsigned id : {0x14, 0x15, 0x1d, 0x1e}) {
        const uint32_t at = word(b, id, 4, 0);
        CHECK(get64(reg + kSram, at) == 0x484);
        for (unsigned i = 1; i < 4; ++i) CHECK(emptyList(at + 8 * i));
    }
    CHECK(word(b, 0x16, 8, 0) + word(b, 0x16, 8, 1) <= 0x5000 && word(b, 0x19, 8, 1) < 0x5000);
    // Its statistics: in the shared memory, reachable for the IPA, with the header.
    const uint32_t shared = word(b, 0x25, 8, 0);
    CHECK(shared == kSmemBase + kItemAt && word(b, 0x24, 8, 1) == 0xb000 && get(fetch(shared, 4).data(), 0) == 12);
    CHECK(seen(shared + 0xaffc, 4, true));
    // No region runs into the canaries before the next one.
    for (uint32_t at : {0x288u, 0x308u, 0x388u, 0x408u, 0x488u, 0x528u, 0x5c8u, 0x668u, 0x708u, 0xb40u, 0x1868u, 0x2898u}) CHECK(get(reg, kSram + at - 4) == 0xdeadbeef);
}
static void hear(uint32_t from, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    const Bytes b(data, data + length);
    CHECK(node == kNode && b.size() >= 7 && b.size() == 7u + (b[5] | b[6] << 8));
    const uint16_t txn = b[1] | b[2] << 8, id = b[3] | b[4] << 8;
    static const Bytes good = {2, 4, 0, 0, 0, 0, 0}, bad = {2, 4, 0, 1, 0, 3, 0};
    if (from == kModemIpaClient && b[0] == 0 && id == 0x21) {
        CHECK(port == kService);
        if (++inits <= is.initSilent) return;
        lookAtInit(b);
        replies.push_back({false, kService, qmi(2, txn, 0x21, is.initRefused ? bad : good)});
        if (is.initRefused) return;
        replies.push_back({true, kUser, qmi(0, 1, 0x20, {0x10, 1, 0, 1})});
        if (is.askRules) {
            Bytes f = {0x15, (uint8_t)(1 + 346), (uint8_t)((1 + 346) >> 8), 2};
            for (bool six : {false, true}) {const Bytes r = ruleRequest(six); f.insert(f.end(), r.begin(), r.end());}
            replies.push_back({true, kUser, qmi(0, 2, 0x23, f)});
        }
        replies.push_back({true, kUser, qmi(0, 3, 0x35, {1, 1, 0, 1})});
    } else if (from == kModemIpaClient && b[0] == 0 && id == 0x24) {
        ++notices;
        CHECK(is.askRules && port == kService);
        const uint8_t *ids = field(b, 0x17, 9);
        CHECK(ids && ids[0] == 2 && get(ids, 1) == 0x81 && get(ids, 5) == 0x82);
        replies.push_back({false, kService, qmi(2, txn, 0x24, good)});
    } else if (from == kModemIpaHost && b[0] == 2) {
        CHECK(port == kUser && field(b, 2, 4) && !get(field(b, 2, 4), 0));
        if (id == 0x23) {const uint8_t *ids = field(b, 0x11, 9); CHECK(ids && ids[0] == 2);}
    } else if (from == kModemIpaHost && b[0] == 4 && id == 0x22) {
        ++completes;
        CHECK(port == kUser);
        // With the talk over it writes its own rules, as it does on this phone; or it has asked for them.
        if (!is.askRules) for (uint32_t at : {0x310u, 0x410u}) put(reg, kSram + at, 0x5555);
    } else CHECK(!"a message the modem does not know");
}

// ---- iOS's side ----
struct Packet {uint32_t network; Bytes ip; bool operator==(const Packet &o) const {return network == o.network && ip == o.ip;}};
static std::vector<Packet> toPhone;
static void received(uint32_t network, const uint8_t *ip, uint32_t bytes, uint32_t version) {
    CHECK(version == ip[0] >> 4u);
    toPhone.push_back({network, Bytes(ip, ip + bytes)});
}
static ModemServices services;
static unsigned polls;
static void turn(unsigned n = 1) {
    while (n--) {
        for (size_t k = replies.size(); k--;) {
            const Message m = replies.front();
            replies.pop_front();
            (m.toHost ? modem_ipa_host : modem_ipa_client)(kNode, m.port, m.data.data(), (uint32_t)m.data.size());
        }
        modem_ipa_poll(&services, kNode);
        if (native_xigua_data[0] && ++polls > 5) native_xigua_data[11] = 1;   // the bridge has agreed on the format
        IOSleep(2);
    }
}
static std::string row(unsigned i) {char s[900] = ""; modem_ipa_row(i, s, sizeof s); return s;}
static int number(const char *name, unsigned i = 0) {
    const std::string s = row(i);
    const size_t at = s.find(name);
    return at == std::string::npos ? -9999 : atoi(s.c_str() + at + strlen(name));
}
static int stage() {return number("st=");}
static int error() {return number("err=");}
static void power() {   // the hardware as the bootloader leaves it
    CHECK(!posix_memalign((void **)&smem, 65536, 0x200000));
    memset(smem, 0, 0x200000);
    asteroids_remote::region.base = smem;
    asteroids_remote::region.size = 0x200000;
    memset(reg + kSram, 0xa5, 0x5000);
    put(reg, 0x40, 0x5000 / 8);
    put(gsi, 0x25040, 0x14);
    put(gsi, 0x25050, 0x14);
    put(smmu, 0, 1u << 10);
    put(smmu, 0x20, 1u << 30 | 1u << 27 | kStreamSlots);
    put(smmu, 0x24, 6u << 28 | kBanks);
    put(smmu, 0x28, 1u << 12 | 5u << 8 | 2u << 4);   // 4K tables, 48 bits in, 40 out
    for (unsigned i = 0; i < 9; ++i) {put(smmu, 0x800 + 4 * i, 1u << 31 | (0x20 + i)); put(smmu, 0xc00 + 4 * i, 1 + i);}   // others' streams
    services.count = 2;
    services.service[0] = {0x31, 0x101, 5};
    services.service[1] = {0x31, 0x201, kService};
    coachz_modem_data_receiver(received);
}
static void start() {
    power();
    QcomSmemPartition part = {};
    modem_ipa_start(part, hear);
}

// ---- packets ----
static std::mt19937 dice(7);
static uint32_t pick(uint32_t least, uint32_t most) {return least + dice() % (most - least + 1);}
static Packet packet(unsigned least = 20, unsigned most = 1500) {
    Packet p = {pick(1, 4), Bytes(pick(least, most))};
    for (auto &b : p.ip) b = (uint8_t)dice();
    p.ip[0] = (dice() & 1 ? 0x40 : 0x60) | (p.ip[0] & 15);
    return p;
}
// A frame as the IPA makes it from the settings of pipe 18 (ENDP_INIT_HDR), padded as the modem may.
static Bytes frame(const Packet &p, unsigned pad = 0) {
    const uint32_t h = get(reg, 0x1000 + 18 * 0x80 + 0x10);
    const unsigned header = bits(h, 5, 0), metadata = bits(h, 12, 7), length = bits(h, 25, 20);
    CHECK(header == 4 && bits(h, 6, 6) && bits(h, 19, 19));
    Bytes b(header);
    b[0] = (uint8_t)pad;
    b[metadata] = (uint8_t)p.network;
    b[length] = (uint8_t)((p.ip.size() + pad) >> 8);
    b[length + 1] = (uint8_t)(p.ip.size() + pad);
    b.insert(b.end(), p.ip.begin(), p.ip.end());
    b.resize(b.size() + pad, 0xee);
    return b;
}
static bool sameAsSent(const Bytes &wire, const Packet &p) {   // what the modem reads: flags, network, length, then the packet
    return wire.size() == p.ip.size() + 4 && !wire[0] && wire[1] == p.network && (unsigned)(wire[2] << 8 | wire[3]) == p.ip.size() && !memcmp(&wire[4], p.ip.data(), p.ip.size());
}
static int sendAll(const std::vector<Packet> &v, size_t &at) {   // as bb_pdp_drain does: batches of one network
    while (at < v.size()) {
        const unsigned room = xigua_baseband_tx_capacity();
        XiguaBasebandTxPacket batch[XiguaBasebandTxBatch];
        unsigned n = 0;
        while (n < room && at + n < v.size() && v[at + n].network == v[at].network) {batch[n] = {v[at + n].ip.data(), (uint32_t)v[at + n].ip.size()}; ++n;}
        if (!n) return EBUSY;
        if (const int rc = xigua_baseband_tx_batch(v[at].network, batch, n)) return rc;
        at += n;
    }
    return 0;
}
static void opened() {
    start();
    turn(40);
    CHECK(stage() == 11 && error() == 0 && inits == 1 + is.initSilent && completes == 1 && !faultCount);
    if (stage() != 11) printf("%s\n%s\n", row(0).c_str(), row(1).c_str());
}

// ---- the cases ----
static void traffic() {
    opened();
    CHECK(modem_ipa_sessions());
    std::vector<Packet> out, in;
    size_t sent = 0;
    for (unsigned round = 0; round < 1500; ++round) {
        for (unsigned n = pick(0, 20); n--;) out.push_back(packet());
        const int rc = sendAll(out, sent);
        CHECK(!rc || rc == EBUSY);
        for (unsigned n = pick(0, 12); n--;) {   // one or a few frames in a buffer
            Bytes b;
            for (unsigned k = pick(1, 2); k--;) {
                const Packet p = packet();
                const Bytes f = frame(p, pick(0, 3));
                in.push_back(p);
                b.insert(b.end(), f.begin(), f.end());
            }
            CHECK(fromModem(b));
        }
        turn();
    }
    for (unsigned i = 0; i < 200 && sent < out.size(); ++i) {sendAll(out, sent); turn();}
    turn(4);
    CHECK(sent == out.size() && toModem.size() == out.size());
    for (size_t i = 0; i < out.size() && i < toModem.size(); ++i) if (!sameAsSent(toModem[i], out[i])) {CHECK(!"a packet out is not as sent"); break;}
    CHECK(toPhone == in && in.size() > 5000 && out.size() > 5000);
    CHECK(stage() == 11 && !faultCount && number("bad ", 1) == 0 && number("refused ", 1) == 0 && number("waiting ", 1) == 0);
}
static void burst() {   // more than the modem has buffers for, then the driver reads them all at once
    opened();
    std::vector<Packet> in;
    for (Packet p = packet(); fromModem(frame(p)); p = packet()) in.push_back(p);
    CHECK(in.size() == 128);
    turn(2);
    CHECK(toPhone == in);
    CHECK(fromModem(frame(in[0])));
    turn();
    CHECK(toPhone.size() == 129 && modem_ipa_busy());
    turn(200);
    CHECK(!modem_ipa_busy());
}
static void rules() {
    opened();
    turn(3);
    CHECK(notices == 1 && number("rules ") == -9999 && number("rules ", 1) == 2 && number("notice ", 1) == 2);
    // Entry 1 of each plain table leads to the rule: its header (equations, route 3, priority 1, number) and the metadata's mask and value.
    for (unsigned six = 0; six < 2; ++six) {
        const uint32_t at = six ? 0x410 : 0x310;
        const Bytes r = fetch(get64(reg + kSram, at), 32);
        const uint64_t h = get64(r.data(), 0);
        CHECK((h & 0xffff) == 0x200 && (h >> 16 & 31) == 3 && (h >> 42 & 0x3ff) == 0x81 + six);
        CHECK(get(r.data(), 8) == 0x00ff0000 && get(r.data(), 12) == 0x00010000 && !get64(r.data(), 16));
        CHECK(emptyList(at - 0x80));
    }
    CHECK(get(reg, 0x404) == 16);
}
static void limit() {   // 1 MB: nothing more goes out, comes in or starts
    opened();
    size_t sent = 0;
    int rc = 0;
    std::vector<Packet> out;
    for (unsigned i = 0; i < 2000 && !rc; ++i) {
        out.push_back(packet(1000));
        rc = sendAll(out, sent);
        CHECK(fromModem(frame(packet(1000))));
        turn();
    }
    uint64_t used = 0;
    for (const auto &b : toModem) used += b.size() - 4;
    for (const auto &p : toPhone) used += p.ip.size();
    CHECK(rc == ENETDOWN && used <= 1 << 20 && used > (1 << 20) - 4000 && !modem_ipa_sessions());
    const size_t before = toPhone.size(), wire = toModem.size();
    const int late = number("late ", 1);   // the one that came with the refusal
    CHECK(late <= 1);
    for (unsigned i = 0; i < 300; ++i) {CHECK(fromModem(frame(packet()))); turn();}   // still taken, so that nothing jams, but not passed on
    sent = 0;
    CHECK(xigua_baseband_tx_capacity() > 0 && sendAll({packet()}, sent) == ENETDOWN);
    CHECK(toPhone.size() == before && toModem.size() == wire && stage() == 11 && number("late ", 1) == late + 300);
}
static void nonsense() {   // what the modem may never send
    opened();
    const Packet good = packet(100, 200);
    const Bytes f = frame(good);
    auto with = [&](std::function<void(Bytes &)> change) {Bytes b = f; change(b); return b;};
    const std::vector<Bytes> bad = {
        with([](Bytes &b) {b[3]++;}),                          // longer than the buffer
        with([](Bytes &b) {b[2] = 0xff; b[3] = 0xff;}), with([](Bytes &b) {b[0] = 0x80;}),   // a command
        with([](Bytes &b) {b[1] = 0;}), with([](Bytes &b) {b[1] = 5;}), with([](Bytes &b) {b[4] = 0x10;}),   // no such network, not IP
        with([](Bytes &b) {b[0] = 0x3f; b[2] = 0; b[3] = 10; b.resize(14);}),   // more padding than packet
        frame({1, [] {Bytes b(1501, 0x45); return b;}()})};
    for (const auto &b : bad) CHECK(fromModem(b));
    CHECK(fromModem({0, 1, 0, 0}) && fromModem({0, 1}) && fromModem(f));
    turn(2);
    CHECK(toPhone == std::vector<Packet>{good} && number("bad ", 1) == (int)bad.size() && stage() == 11);
    size_t sent = 0;
    CHECK(sendAll({{1, Bytes(1501, 0x45)}}, sent) == EMSGSIZE);
    const XiguaBasebandTxPacket one = {good.ip.data(), (uint32_t)good.ip.size()};
    CHECK(xigua_baseband_tx_batch(0, &one, 1) == EINVAL && xigua_baseband_tx_batch(5, &one, 1) == EINVAL && toModem.empty());
}
static void levelOne() {opened(); CHECK(modem_ipa_level() == 1 && !modem_ipa_sessions());}
static void off() {
    start();
    turn(5);
    CHECK(!modem_ipa_level() && !touched && !modem_ipa_row(0, nullptr, 0) && xigua_baseband_tx_capacity() == 0 && !native_xigua_data[0] && !inits);
}
static void stops(int step, int why) {
    start();
    turn(30);
    CHECK(stage() == -step && error() == why && !modem_ipa_level() && !modem_ipa_sessions() && !native_xigua_data[0] && xigua_baseband_tx_capacity() == 0);
    if (step <= 2) CHECK(!touched);   // no register before the clock and the firmware
}
static void jammed() {   // the modem takes nothing more
    opened();
    is.stuck = true;
    std::vector<Packet> out;
    for (unsigned i = 0; i < 100; ++i) out.push_back(packet());
    size_t sent = 0;
    for (unsigned i = 0; i < 1000; ++i) {sendAll(out, sent); turn();}
    CHECK(sent == 64 && stage() == 11);
    turn(700);
    CHECK(stage() == -11 && error() == -ETIMEDOUT && !modem_ipa_sessions() && xigua_baseband_tx_capacity() == 0);
}
static void astray() {   // a write outside of its memory: seen, and the end
    opened();
    is.wild = true;
    CHECK(fromModem(frame(packet())));
    turn(600);
    CHECK(stage() == -11 && error() == -EFAULT);
}
int main() {
    static const struct {const char *name; std::function<void()> set, run;} cases[] = {
        {"packets both ways", [] {is.mb = 4095;}, traffic},
        {"the same with slow hardware", [] {is.slow = true; is.mb = 4095;}, traffic},
        {"all buffers at once", [] {}, burst},
        {"the modem asks for rules", [] {is.askRules = true;}, rules},
        {"the limit", [] {is.mb = 1;}, limit},
        {"nonsense from the modem", [] {}, nonsense},
        {"modem-data=1", [] {is.level = 1;}, levelOne},
        {"modem-data=0", [] {is.level = 0;}, off},
        {"no clock", [] {is.clockRefused = true;}, [] {stops(1, -60);}},
        {"no firmware", [] {is.firmwareRefused = true;}, [] {stops(2, -1);}},
        {"the firmware does not run", [] {is.firmwareOff = true;}, [] {stops(5, -ENODEV);}},
        {"commands are not done", [] {is.commandsLost = true;}, [] {stops(7, -ETIMEDOUT);}},
        {"the modem refuses", [] {is.initRefused = true;}, [] {stops(9, -3);}},
        {"the modem answers the third time", [] {is.initSilent = 2;}, [] {start(); for (unsigned i = 0; i < 6000 && stage() != 11; ++i) turn(); CHECK(stage() == 11 && inits == 3 && time_ns > 11000000000);}},
        {"the way out jams", [] {}, jammed},
        {"an access astray", [] {}, astray},
    };
    int bad = 0;
    for (const auto &c : cases) {
        fflush(stdout);
        const pid_t pid = fork();
        if (!pid) {current = c.name; c.set(); c.run(); fflush(stdout); _exit(failed ? 1 : 0);}
        int status = 0;
        waitpid(pid, &status, 0);
        if (status) {++bad; printf("modem ipa: %s: FAILED (%x)\n", c.name, status);}
    }
    if (!bad) puts("modem ipa: ok");
    return bad != 0;
}
