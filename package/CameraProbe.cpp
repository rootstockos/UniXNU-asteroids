// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the cameras' bring-up (camera=N, off by default): the kernel's side of CameraHw.c, which has the steps. 1 looks and changes nothing,
// 2 wakes the two regulator chips, 3 asks the ultrawide and the tele camera for their IDs, 4 takes the ultrawide camera's test picture, 5 a real one.
// It runs once, camera-delay=N seconds (60) after the GPU, on a thread of its own, and then everything is off again. A small copy of the last
// picture goes to the log (scripts/camera-picture.py makes an image of it).
#ifdef KERNEL
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "BootResetCore.h"
#else
#include "camera_host.h"
#endif
#include "AppsSmmuLock.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KProgram.h"
#include "CameraHw.h"
#include "CameraProbe.h"
#include "Sm8550AppsSmmu.h"
extern "C" int asteroids_video_rails(uint32_t level);   // AdspProbe.cpp: cx and mx at this level at least, and the bus clock MM1
extern "C" void thread_set_thread_name(thread_t, const char *);
extern "C" volatile int32_t native_gpu_addon_stage;

namespace {
constexpr struct {uint64_t base, size;} kWindows[CameraRegions] = {
    {0x00100000, 0x27000}, {0x0f100000, 0x60000}, {0x0adb0000, 0x40000}, {0x0ac16000, 0x1000}, {0x0acea000, 0x2000}, {0x0ac62000, 0x4000}, {0x0ac19000, 0xb000},
};
constexpr uint32_t kLevel = 256;              // of cx and mx: nominal, as the VPU asks for
constexpr uint16_t kStreams[2] = {0x880, 0x8a0};
constexpr uint32_t kIova = 0x10000000, kIovaStep = 0x01000000, kBuffer = (CAMERA_FRAME + 0x3fff) & ~0x3fffu, kTablePages = 8;

struct Camera {
    volatile uint8_t *window[CameraRegions], *smmu;
    IOBufferMemoryDescriptor *memory;          // for good: the domain stays, too
    uint8_t *va;
    ArmSmmu4KRange range[2];
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KContextConfig context;
    struct sm8550_apps_smmu_domain domain;
    bool routed;
    unsigned level;
    struct camera_state state;
};
Camera *gCamera;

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
volatile uint32_t *mapped(uint64_t base, uint64_t size, IOMemoryMap **keep) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    *keep = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    return *keep ? reinterpret_cast<volatile uint32_t *>((*keep)->getVirtualAddress()) : nullptr;
}
// The regulator chips' reset lines: PMR735B (SPMI SID 5) GPIO 3 and 4, an output that is high when the chip may run. As AsteroidsWifi.cpp
// drives GPIO 1 of the same chip.
int pmicGpio(unsigned gpio, bool high) {
    const uint32_t ppid = 0x588 + gpio - 1;
    IOMemoryMap *map[3] = {};
    br_arbiter arb = {mapped(0xc400000, 0x3000, &map[0]), mapped(0xc42d000, 0x4000, &map[1]), 0};
    int rc = -ENOMEM, apid = -1;
    if (arb.core && arb.cnfg) {
        const uint32_t apids = arb.core[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
        for (uint32_t i = 0; i < apids && i < 1024; ++i) {
            const uint32_t entry = arb.core[(BR_APID_MAP + 4 * i) / 4];
            if (entry && (entry >> 8 & 0xfff) == ppid && (arb.cnfg[(BR_CNFG_OWNER + 4 * i) / 4] & 7u) == arb.ee) apid = (int)i;
        }
        rc = -ENXIO;   // not ours to write
        volatile uint32_t *channel = apid < 0 ? nullptr : mapped(0xc500000 + (uint64_t)BR_CHNL_APID_STRIDE * (unsigned)apid, BR_CHNL_APID_STRIDE, &map[2]);
        if (channel) {
            const uint8_t writes[3][2] = {{0x44, (uint8_t)(high ? 0x80 : 0)}, {0x40, 1}, {0x46, 0x80}};   // level, output, enabled
            rc = 0;
            for (unsigned i = 0; i < 3 && !rc; ++i) rc = br_write8(channel, 0, writes[i][0], writes[i][1]) ? -EIO : 0;
        }
    }
    for (IOMemoryMap *m : map) if (m) m->release();
    return rc;
}
#endif

volatile uint8_t *window(uint64_t base, uint64_t size) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;   // kept
    if (memory) memory->release();
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
}
uint32_t read(void *, uint32_t region, uint32_t at) {return load32(gCamera->window[region] + at);}
void write(void *, uint32_t region, uint32_t at, uint32_t value) {barrier(); store32(gCamera->window[region] + at, value); barrier();}
void delay(void *, uint32_t us) {IODelay(us);}
void sleep(void *, unsigned ms) {IOSleep(ms);}
void say(void *, const char *name) {IOLog("[camera] %s\n", name); IOSleep(100);}   // a moment for the log before the step
int rails(void *) {return asteroids_video_rails(kLevel);}
int reset(void *, unsigned chip, bool released) {return pmicGpio(3 + chip, released);}

uint32_t smmuRead(void *, uint32_t at) {return load32(gCamera->smmu + at);}
void smmuWrite(void *, uint32_t at, uint32_t value) {barrier(); store32(gCamera->smmu + at, value); barrier();}
const ArmSmmu4KIo kIo = {nullptr, (size_t)SM8550_APPS_SMMU_SIZE,
    [](void *, size_t at, uint32_t *value) {*value = load32(gCamera->smmu + at); return 0;},
    [](void *, size_t at, uint64_t *value) {*value = load64(gCamera->smmu + at); return 0;},
    [](void *, size_t at, uint32_t value) {barrier(); store32(gCamera->smmu + at, value); barrier(); return 0;},
    [](void *, size_t at, uint64_t value) {barrier(); store64(gCamera->smmu + at, value); barrier(); return 0;},
    [](void *) {barrier(); return 0;}};
// The two buffers, and a domain in which the writer sees them and nothing else: a write past a frame's end is a fault, not a stray write.
int memory(void *, uint32_t iova[2]) {
    Camera &c = *gCamera;
    static const uint8_t oas[6] = {32, 36, 40, 42, 44, 48};
    const size_t bytes = 2 * kBuffer + kTablePages * 4096;
    if (!(c.smmu = window(SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE))) return -ENOMEM;
    c.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes, 0xffffff000ull);
    if (!c.memory || c.memory->prepare() != kIOReturnSuccess) return -ENOMEM;
    c.va = static_cast<uint8_t *>(c.memory->getBytesNoCopy());
    bzero(c.va, bytes);
    IOByteCount length = 0;
    const uint64_t pa = c.memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!pa || (pa & 4095) || length < bytes) return -ENOMEM;
    AppsSmmuLock guard;
    if (!guard.ready()) return -EBUSY;
    const sm8550_apps_smmu_io io = {nullptr, smmuRead, smmuWrite};
    int rc = sm8550_apps_smmu_pick(&io, kStreams, 2, &c.domain);
    if (rc) return rc;
    const unsigned code = c.domain.id2 >> 4 & 15;
    if (code > 5) return -ENOTSUP;
    for (unsigned i = 0; i < 2; ++i) {
        iova[i] = kIova + i * kIovaStep;
        c.range[i] = {iova[i], pa + i * kBuffer, kBuffer, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    }
    c.config = {32, oas[code], pa + 2 * kBuffer, 2 * kBuffer / 4096};
    if ((rc = ArmSmmu4KBuild(&c.config, c.range, 2, reinterpret_cast<uint64_t *>(c.va + 2 * kBuffer), kTablePages, &c.tables))) return -1000 - rc;
    clean(c.va, bytes);
    c.context.lower = &c.config;
    c.context.lower_tables = &c.tables;
    c.context.id0 = c.domain.id0;
    c.context.id2 = c.domain.id2;
    c.context.asid = c.domain.asid;
    ArmSmmu4KProgramResult result = {};
    if ((rc = ArmSmmu4KProgramDisabledContext(&kIo, c.domain.bank, &c.context, 100000, &result))) return -2000 - rc;
    if ((rc = sm8550_apps_smmu_route(&io, &c.domain))) return rc;
    c.routed = true;
    return 0;
}
const uint8_t *picture(void *, unsigned buffer) {
    const uint8_t *at = gCamera->va + buffer * kBuffer;
    clean(at, CAMERA_FRAME);
    return at;
}
uint32_t fault(void *) {
    const Camera &c = *gCamera;
    return c.routed ? load32(c.smmu + (c.domain.pages + c.domain.bank) * 4096 + 0x58) : 0;
}
const camera_io kCamera = {{nullptr, read, write, delay}, nullptr, sleep, rails, reset, memory, picture, fault, say};

void run(void *, wait_result_t) {
    Camera &c = *gCamera;
    unsigned wait = 60;
    PE_parse_boot_argn("camera-delay", &wait, sizeof wait);
    thread_set_thread_name(current_thread(), "camera-start");
    while (native_gpu_addon_stage < 1) IOSleep(1000);
    IOSleep(wait * 1000);
    bool ok = true;
    for (unsigned i = 0; i < CameraRegions; ++i) ok = ok && (c.window[i] = window(kWindows[i].base, kWindows[i].size));
    if (ok) camera_run(&kCamera, &c.state, (int)c.level);
    IOLog("[camera] end: level %u step %d error %d at %x: %x, windows %d\n", c.level, c.state.step, c.state.error, c.state.at, c.state.value, ok);
    thread_terminate(current_thread());
}
}  // namespace

void asteroids_camera_probe(void) {
    unsigned level = 0;
    if (!PE_parse_boot_argn("camera", &level, sizeof level) || !level || level > CameraPicture || gCamera) return;
    Camera *c = IOMallocType(Camera);
    if (!c) return;
    c->level = level;
    __atomic_store_n(&gCamera, c, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
int asteroids_camera_row(unsigned index, char *out, size_t cap) {
    const Camera *c = __atomic_load_n(&gCamera, __ATOMIC_ACQUIRE);
    return c ? camera_row(&c->state, index, out, cap) : 0;
}
