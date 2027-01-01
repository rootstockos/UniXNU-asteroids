// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the cameras' bring-up (camera=N; board.toml has 6 for iOS): the kernel's side of CameraHw.c, which has the steps. 1 looks and changes nothing,
// 2 wakes the two regulator chips, 3 asks the cameras for their IDs, 4 takes the ultrawide camera's test picture, 5 a real one.
// It runs once, camera-delay=N seconds (60) after the GPU, on a thread of its own, and then everything is off again. A small copy of the last
// picture goes to the log (scripts/camera-picture.py makes an image of it).
// 6 is the working mode: nothing runs at the start, and iOS's capture plug-in gets the frames of the camera it names through
// CameraService.cpp.
#ifdef KERNEL
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <mach/kmod.h>
#include "BoardClasses.h"
#include "BootResetCore.h"
#else
#include "camera_host.h"
#endif
#include "AppsSmmuLock.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KProgram.h"
#include "CameraHw.h"
#include "CameraLight.h"
#include "CameraProbe.h"
#define KERNEL_CAMERA 1
#include "CameraService.h"
#include "Sm8550AppsSmmu.h"
extern "C" int asteroids_video_rails(uint32_t level);   // AdspProbe.cpp: cx and mx at this level at least, and the bus clock MM1
extern "C" void thread_set_thread_name(thread_t, const char *);
#ifdef KERNEL
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void asteroids_camera_static_init(void) __asm__("__GLOBAL__sub_I_CameraService.cpp");   // the classes of CameraService.cpp
#endif
extern "C" volatile int32_t native_gpu_addon_stage;
extern "C" int sheng_fw_open(const char *path, void **handle, uint64_t *size);
extern "C" int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
extern "C" void sheng_fw_close(void *handle);

namespace {
constexpr struct {uint64_t base, size;} kWindows[CameraRegions] = {
    {0x00100000, 0x27000}, {0x0f100000, 0x60000}, {0x0adb0000, 0x40000}, {0x0ac15000, 0x1000}, {0x0ac16000, 0x1000}, {0x0ace4000, 0x8000}, {0x0ac62000, 0x4000},
    {0x0ac19000, 0xb000},
};
constexpr uint32_t kLevel = 256;              // of cx and mx: nominal, as the VPU asks for
constexpr uint16_t kStreams[2] = {0x880, 0x8a0};
constexpr uint32_t kIova = 0x10000000, kSmall = (CAMERA_FRAME + 0x3fff) & ~0x3fffu, kTablePages = 28;
constexpr unsigned kNone = CAMERA_SLOTS, kLines = 192;
// The other cameras' settings (scripts/camera_sensors.py): 16-bit words, for each sensor its ID, the number of words (low, high) and the words.
constexpr char kSettings[] = "/private/var/ngpu/firmware/camera/sensors.bin";
constexpr uint64_t kMostSettings = 256 * 1024;
constexpr uint32_t kReady = 3000;              // ms the cameras stay ready after the last picture

struct Camera {
    volatile uint8_t *window[CameraRegions], *smmu;
    IOBufferMemoryDescriptor *memory;          // for good: the domain stays, too
    uint8_t *va;
    uint64_t pa;
    uint32_t buffer, bytes;                    // of a slot; of the frames in it now
    uint16_t *settings;
    uint32_t words;
    ArmSmmu4KRange range[CAMERA_SLOTS];
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KContextConfig context;
    struct sm8550_apps_smmu_domain domain;
    bool routed;
    unsigned level;
    struct camera_state state;
};
Camera *gCamera;

// The working mode. The thread owns the hardware; the lock guards what it shares with the callers.
struct Line {uint32_t number; char text[ASTEROIDS_CAMERA_LOG_LINE];};
struct Service {
    IOLock *lock;
    const void *owner;                          // null: nobody wants pictures
    unsigned which;                             // the camera they want
    bool open, resting;                         // the thread's; resting: nobody wants pictures, but the cameras are still ready
    uint64_t off, idle;                         // until then; and when there may be time for camera_idle() again
    unsigned writing, latest, held;             // slots
    unsigned long long number, time, taken;
    uint32_t exposure, starts, failures;
    uint32_t focus, lens;                       // where the lens shall go, and where it was for the latest frame
    bool stepped;                               // it was sent somewhere since then;
    unsigned blurred;                           // so many frames from now on show it moving
    uint64_t soon;                              // later than this, and the next frame but one is one of them
    int error;
    struct camera_state last;                   // of the last failure
    const void *lit;                            // who switched the lights on; the service itself: whoever did before the start
    uint64_t until;                             // the lights go off then, unless they are asked for again
    unsigned tries;                             // so often they did not
    struct camera_light light;
    uint64_t flashed;                           // when the last flash began
    uint32_t flashes;
    int dark;                                   // what the last change of the lights came to
    Line *line;
    volatile uint32_t lines;
    uint32_t told;
};
Service *gService;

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
// One peripheral of a power chip, by its SID and number, if it is ours to write.
struct Pmic {
    IOMemoryMap *map[4] = {};
    br_arbiter arb = {nullptr, nullptr, 0};
    volatile uint32_t *channel = nullptr, *watched = nullptr;
    int apid = -1;
    int open(uint32_t ppid) {
        arb.core = mapped(0xc400000, 0x3000, &map[0]);
        arb.cnfg = mapped(0xc42d000, 0x4000, &map[1]);
        if (!arb.core || !arb.cnfg) return -ENOMEM;
        const uint32_t apids = arb.core[BR_FEATURES / 4] & BR_FEATURES_APIDS_MASK;
        for (uint32_t i = 0; i < apids && i < 1024; ++i) {
            const uint32_t entry = arb.core[(BR_APID_MAP + 4 * i) / 4];
            if (entry && (entry >> 8 & 0xfff) == ppid && (arb.cnfg[(BR_CNFG_OWNER + 4 * i) / 4] & 7u) == arb.ee) apid = (int)i;
        }
        if (apid < 0) return -ENXIO;
        channel = mapped(0xc500000 + (uint64_t)BR_CHNL_APID_STRIDE * (unsigned)apid, BR_CHNL_APID_STRIDE, &map[2]);
        return channel ? 0 : -ENOMEM;
    }
    int write(uint8_t at, uint8_t value) {return br_write8(channel, 0, at, value) ? -EIO : 0;}
    int read(uint8_t at, uint8_t *value) {
        if (!watched) watched = mapped(0xc440000, 0x8000, &map[3]);
        return !watched ? -ENOMEM : br_read8(watched, &arb, apid, at, value) ? -EIO : 0;
    }
    ~Pmic() {for (IOMemoryMap *m : map) if (m) m->release();}
};
// The regulator chips' reset lines: PMR735B (SPMI SID 5) GPIO 3 and 4, an output that is high when the chip may run. As AsteroidsWifi.cpp
// drives GPIO 1 of the same chip.
int pmicGpio(unsigned gpio, bool high) {
    Pmic pmic;
    int rc = pmic.open(0x588 + gpio - 1);
    const uint8_t writes[3][2] = {{0x44, (uint8_t)(high ? 0x80 : 0)}, {0x40, 1}, {0x46, 0x80}};   // level, output, enabled
    for (unsigned i = 0; i < 3 && !rc; ++i) rc = pmic.write(writes[i][0], writes[i][1]);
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
void say(void *, const char *name) {if (gService) return; IOLog("[camera] %s\n", name); IOSleep(100);}   // a moment for the log before the step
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
// The buffers. In the working mode they are taken before iOS starts, while there is memory in one piece; without 45 MB of it there is only the
// ultrawide camera.
bool allocate(uint32_t buffer) {
    Camera &c = *gCamera;
    if (c.pa) return true;
    const size_t bytes = (size_t)buffer * CAMERA_SLOTS + kTablePages * 4096;
    c.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes, 0xffffff000ull);
    if (!c.memory) return false;
    if (c.memory->prepare() != kIOReturnSuccess) {OSSafeReleaseNULL(c.memory); return false;}
    c.va = static_cast<uint8_t *>(c.memory->getBytesNoCopy());
    bzero(c.va, bytes);
    IOByteCount length = 0;
    const uint64_t pa = c.memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!pa || (pa & 4095) || length < bytes) return false;
    c.pa = pa;
    c.buffer = buffer;
    return true;
}
// A domain in which the writer sees the buffers, with a gap behind each, and nothing else: a write past a frame's end is a fault, not a stray write.
int memory(void *, uint32_t bytes, uint32_t *iova) {
    Camera &c = *gCamera;
    static const uint8_t oas[6] = {32, 36, 40, 42, 44, 48};
    *iova = kIova;
    if (c.buffer && bytes > c.buffer) return -ENOMEM;
    c.bytes = bytes;
    if (c.routed) return 0;
    if ((!c.smmu && !(c.smmu = window(SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE))) || !allocate(kSmall)) return -ENOMEM;
    const uint32_t all = c.buffer * CAMERA_SLOTS;
    AppsSmmuLock guard;
    if (!guard.ready()) return -EBUSY;
    const sm8550_apps_smmu_io io = {nullptr, smmuRead, smmuWrite};
    int rc = sm8550_apps_smmu_pick(&io, kStreams, 2, &c.domain);
    if (rc) return rc;
    const unsigned code = c.domain.id2 >> 4 & 15;
    if (code > 5) return -ENOTSUP;
    for (unsigned i = 0; i < CAMERA_SLOTS; ++i) c.range[i] = {kIova + i * CAMERA_STEP, c.pa + i * c.buffer, c.buffer, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    c.config = {32, oas[code], c.pa + all, all / 4096};
    if ((rc = ArmSmmu4KBuild(&c.config, c.range, CAMERA_SLOTS, reinterpret_cast<uint64_t *>(c.va + all), kTablePages, &c.tables))) return -1000 - rc;
    clean(c.va, all + kTablePages * 4096);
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
const uint8_t *picture(void *, unsigned slot) {
    uint8_t *at = gCamera->va + slot * gCamera->buffer;
    clean(at, gCamera->bytes);
    return at;
}
const uint16_t *settings(void *, uint16_t id, uint32_t *count) {
    Camera &c = *gCamera;
    if (!c.settings) {
        void *file = nullptr;
        uint64_t size = 0;
        if (sheng_fw_open(kSettings, &file, &size)) return nullptr;
        uint16_t *words = size && size <= kMostSettings ? static_cast<uint16_t *>(IOMallocData(size)) : nullptr;
        const bool ok = words && !sheng_fw_read(file, 0, words, size);
        sheng_fw_close(file);
        if (!ok) {
            if (words) IOFreeData(words, size);
            return nullptr;
        }
        c.settings = words;
        c.words = (uint32_t)(size / 2);
    }
    for (uint32_t at = 0; c.words - at > 3;) {
        const uint32_t n = c.settings[at + 1] | (uint32_t)c.settings[at + 2] << 16;
        if (n > c.words - at - 3) break;
        if (c.settings[at] == id) {*count = n; return c.settings + at + 3;}
        at += 3 + n;
    }
    return nullptr;
}
uint32_t fault(void *) {
    const Camera &c = *gCamera;
    return c.routed ? load32(c.smmu + (c.domain.pages + c.domain.bank) * 4096 + 0x58) & 0xc00001fe : 0;   // the others tell the tables' format
}
void closing(void *) {if (gService) asteroids_icp_leave();}
const camera_io kCamera = {{nullptr, read, write, delay}, nullptr, sleep, rails, reset, memory, picture, settings, fault, say, closing};

bool windows() {
    Camera &c = *gCamera;
    for (unsigned i = 0; i < CameraRegions; ++i) if (!c.window[i] && !(c.window[i] = window(kWindows[i].base, kWindows[i].size))) return false;
    return true;
}

// The lens, one step for each frame. The sensor's lines are exposed one after the other: a step between two frames shows in the first one after
// it, and one that comes late in the second too.
void aim(uint32_t focus) {
    Camera &c = *gCamera;
    Service &s = *gService;
    if (s.stepped || c.state.lens == LensNone || c.state.lens == focus) return;
    camera_lens(&kCamera, &c.state, focus);
    s.stepped = true;
    s.blurred = mach_absolute_time() > s.soon ? 2 : 1;
}

// One round of the working mode's thread; the milliseconds until the next, 0: when somebody asks. A new frame is asked for before the last one
// is looked at: the tele camera leaves 12 ms between two pictures.
unsigned turn() {
    Camera &c = *gCamera;
    Service &s = *gService;
    IOLockLock(s.lock);
    const bool wanted = s.owner;
    const uint32_t exposure = s.exposure, focus = s.focus;
    const unsigned which = s.which;
    IOLockUnlock(s.lock);
    if (!wanted) {
        // iOS stops one camera before it starts another, as from 1x to 0.5x.
        if (s.open) {
            camera_rest(&kCamera, &c.state);
            clock_interval_to_deadline(kReady, 1000000, &s.off);
            s.resting = true;
        }
        s.open = false;
        if (!s.resting) return 0;
        if (mach_absolute_time() < s.off) return camera_idle(&kCamera, &c.state) ? 20 : 100;
        camera_close(&kCamera, &c.state);
        s.resting = false;
        return 0;
    }
    s.resting = false;
    int rc;
    if (!s.open || c.state.which != which) {
        ++s.starts;
        rc = windows() ? camera_open(&kCamera, &c.state, which, exposure) : -ENOMEM;
        s.open = !rc;
        s.writing = 0;
        s.stepped = true;                       // not before the first frame
        s.blurred = 0;
        clock_interval_to_deadline(100, 1000000, &s.idle);
        if (!rc) {asteroids_icp_join(); return 1;}
    } else if (!(rc = camera_look(&kCamera, &c.state))) {
        aim(focus);
        return 1;
    } else if (rc > 0) {
        const unsigned done = s.writing;
        const uint64_t time = mach_absolute_time();
        IOLockLock(s.lock);
        s.latest = kNone;                       // its slot may be the only free one
        for (s.writing = 0; s.writing == done || s.writing == s.held;) ++s.writing;
        IOLockUnlock(s.lock);
        camera_ask(&kCamera, &c.state, s.writing);
        picture(nullptr, done);
        IOLockLock(s.lock);
        if (s.which == which) {                 // else it is of a camera nobody wants any more
            s.latest = done;
            s.time = time;
            s.lens = c.state.lens | (s.blurred && c.state.lens != LensNone ? ASTEROIDS_CAMERA_LENS_MOVED : 0);
            ++s.number;
            s.failures = 0;
            IOLockWakeup(s.lock, &s.number, false);
        }
        IOLockUnlock(s.lock);
        s.stepped = false;
        if (s.blurred) --s.blurred;
        clock_interval_to_deadline(10, 1000000, &s.soon);
        if (exposure && exposure != c.state.exposure) camera_expose(&kCamera, &c.state, exposure);
        aim(focus);
        if (mach_absolute_time() < s.idle || !camera_idle(&kCamera, &c.state)) return 26;
        clock_interval_to_deadline(20, 1000000, &s.idle);
        return 1;
    } else {
        camera_close(&kCamera, &c.state);
        s.open = false;
    }
    // Three times in a row, and it is over until the next start.
    s.last = c.state;
    IOLockLock(s.lock);
    s.error = rc;
    if (++s.failures >= 3) {s.owner = nullptr; s.failures = 0;}
    IOLockWakeup(s.lock, &s.number, false);
    IOLockUnlock(s.lock);
    return 200;
}
#ifdef KERNEL
void serve(void *, wait_result_t) {
    Service &s = *gService;
    thread_set_thread_name(current_thread(), "camera-frames");
    for (;;) {
        const unsigned ms = turn();
        if (ms && ms < 5) {IOSleep(ms); continue;}
        IOLockLock(s.lock);
        if (ms) {
            // The lens is not kept waiting.
            const uint32_t lens = gCamera->state.lens;
            uint64_t end = 0;
            clock_interval_to_deadline(ms, 1000000, &end);
            if (s.resting ? !s.owner : s.which == gCamera->state.which && (s.stepped || lens == LensNone || lens == s.focus)) IOLockSleepDeadline(s.lock, &s.focus, end, THREAD_UNINT);
        } else if (!s.owner) IOLockSleep(s.lock, &s.owner, THREAD_UNINT);
        IOLockUnlock(s.lock);
    }
}
#endif

void run(void *, wait_result_t) {
    Camera &c = *gCamera;
    unsigned wait = 60;
    PE_parse_boot_argn("camera-delay", &wait, sizeof wait);
    thread_set_thread_name(current_thread(), "camera-start");
    while (native_gpu_addon_stage < 1) IOSleep(1000);
    IOSleep(wait * 1000);
    const bool ok = windows();
    if (ok) camera_run(&kCamera, &c.state, (int)c.level);
    IOLog("[camera] end: level %u step %d error %d at %x: %x, windows %d\n", c.level, c.state.step, c.state.error, c.state.at, c.state.value, ok);
    thread_terminate(current_thread());
}
#ifdef KERNEL
// iOS shows its Camera app on a device with a still camera, and MobileGestalt reads that from /arm-io/isp, Apple's image processor (camera-rear,
// camera-front). There is none here: the node only says which cameras the phone has, for a board that describes them in /product/camera
// (board.toml). It has no 'compatible' and is no service, so no driver matches it. In place before launchd, which reads the device tree.
void describe() {
    IORegistryEntry *product = IORegistryEntry::fromPath("/product/camera", gIODTPlane), *bus = nullptr, *isp = nullptr;
    uint32_t one = 1;
    char type[] = "isp";
    if (!product) return;
    bool ok = (bus = IORegistryEntry::fromPath("/arm-io", gIODTPlane)) && (isp = new IORegistryEntry) && isp->init() &&
        isp->setProperty("camera-rear", &one, sizeof one) && isp->setProperty("camera-front", &one, sizeof one) &&
        isp->setProperty("device_type", type, sizeof type);
    if (ok) {
        isp->setName(type, gIODTPlane);
        ok = isp->attachToParent(bus, gIODTPlane);
    }
    IOLog("[camera] described to the system: %d\n", ok);
    OSSafeReleaseNULL(isp);   // the tree keeps it
    OSSafeReleaseNULL(bus);
    product->release();
}
#endif
}  // namespace

// ---- the callers of the working mode ----
static uint32_t exposureOf(uint64_t asked) {return (uint32_t)(asked < 64 ? 64 : asked > 1u << 24 ? 1u << 24 : asked);}
static uint32_t focusOf(uint64_t asked) {return (uint32_t)(asked > LensMost ? (uint64_t)LensMost : asked);}
int asteroids_camera_start(const void *owner, uint64_t which, uint64_t exposure, uint64_t focus, uint64_t out[5]) {
    Service *s = gService;
    struct camera_shape shape;
    if (!s) return -ENXIO;
    if (which >= Cameras || !camera_shape((unsigned)which, &shape)) return -EINVAL;
    out[0] = shape.width;
    out[1] = shape.height;
    out[2] = shape.line;
    out[3] = gCamera->buffer;
    out[4] = shape.order | (shape.turned ? 256u : 0);
    IOLockLock(s->lock);
    if (s->owner != owner || s->which != which) {
        s->owner = owner;
        s->latest = s->held = kNone;
        s->which = (unsigned)which;
        s->exposure = exposureOf(exposure);
        s->focus = focusOf(focus);
        s->error = 0;
        s->failures = 0;
        IOLockWakeup(s->lock, &s->owner, false);
        IOLockWakeup(s->lock, &s->focus, false);
    }
    IOLockUnlock(s->lock);
    return 0;
}
void asteroids_camera_stop(const void *owner) {
    Service *s = gService;
    if (!s) return;
    IOLockLock(s->lock);
    if (s->owner == owner) {
        s->owner = nullptr;
        s->latest = s->held = kNone;
        IOLockWakeup(s->lock, &s->number, false);
    }
    IOLockUnlock(s->lock);
}
int asteroids_camera_next(const void *owner, uint64_t after, unsigned ms, uint64_t out[5]) {
    Service *s = gService;
    if (!s) return -ENXIO;
    uint64_t end = 0;
    clock_interval_to_deadline(ms > 1000 ? 1000 : ms, 1000000, &end);
    int rc = 0;
    IOLockLock(s->lock);
    while (!rc && s->owner == owner && (s->latest == kNone || s->number <= after))
        if (IOLockSleepDeadline(s->lock, &s->number, end, THREAD_UNINT) == THREAD_TIMED_OUT) rc = 1;
    if (s->owner != owner) rc = s->error ? s->error : -ENXIO;
    if (!rc) {
        s->held = s->latest;
        ++s->taken;
        out[0] = s->held;
        out[1] = s->number;
        out[2] = s->time;
        out[3] = gCamera->state.exposure;
        out[4] = s->lens;
    }
    IOLockUnlock(s->lock);
    return rc;
}
int asteroids_camera_expose(const void *owner, uint64_t exposure) {
    Service *s = gService;
    if (!s) return -ENXIO;
    IOLockLock(s->lock);
    const bool his = s->owner == owner;
    if (his) s->exposure = exposureOf(exposure);
    IOLockUnlock(s->lock);
    return his ? 0 : -ENXIO;
}
int asteroids_camera_focus(const void *owner, uint64_t position) {
    Service *s = gService;
    if (!s) return -ENXIO;
    IOLockLock(s->lock);
    const bool his = s->owner == owner;
    if (his) {
        s->focus = focusOf(position);
        IOLockWakeup(s->lock, &s->focus, false);
    }
    IOLockUnlock(s->lock);
    return his ? 0 : -ENXIO;
}
int asteroids_camera_draw(const void *owner, const struct asteroids_camera_drawing *ask, uint64_t out[4]) {
    Service *s = gService;
    if (!s) return -ENXIO;
    IOLockLock(s->lock);
    const bool his = s->owner == owner;
    IOLockUnlock(s->lock);
    return his ? asteroids_icp_draw(ask, out) : -EPERM;
}
// The lights: they need no camera, and one that stops leaves them on, as iOS's torch does. They go off with whoever switched them on.
static int light(Service *s, unsigned ma, unsigned ms) {
    Pmic pmic;
    const int rc = pmic.open(LightPeripheral);
    if (rc) return rc;
    s->light.context = &pmic;
    s->light.read = [](void *p, uint8_t at, uint8_t *value) {return static_cast<Pmic *>(p)->read(at, value);};
    s->light.write = [](void *p, uint8_t at, uint8_t value) {return static_cast<Pmic *>(p)->write(at, value);};
    return camera_light_set(&s->light, ma, ms);
}
int asteroids_camera_light(const void *owner, uint64_t ma, uint64_t ms) {
    Service *s = gService;
    if (!s) return -ENXIO;
    uint64_t pause = 0;
    clock_interval_to_deadline(LightPause, 1000000, &pause);
    IOLockLock(s->lock);
    const uint64_t now = mach_absolute_time();
    int rc = -EBUSY;
    if (ma && ms && s->flashed && now - s->flashed < pause - now) ;       // the lights have to cool down
    else if (ma || s->lit == owner) {
        rc = s->dark = light(s, (unsigned)(ma > 10000 ? 10000 : ma), (unsigned)(ms > 10000 ? 10000 : ms));
        if (ma && ms && !rc) {
            s->flashed = now;
            ++s->flashes;
        }
        if (ma || !rc) s->lit = ma ? owner : nullptr;      // until they are off for certain
        s->until = s->tries = 0;
        if (!rc) clock_interval_to_deadline(LightForgotten, 1000000, &s->until);
        IOLockWakeup(s->lock, &s->lit, false);
    } else rc = 0;
    IOLockUnlock(s->lock);
    return rc;
}
// The torch has no timer in the chip, and its heat is looked at only when it is asked for again, which the plug-in does every two seconds. So when
// nobody asks any more (the program hangs), when the lights did not go off as they should, and after a start with the lights on, they are switched
// off here. Locked. How many milliseconds until the next look; 0: they are off.
static unsigned darken(Service *s) {
    if (!s->lit) return 0;
    if (mach_absolute_time() < s->until) return 1000;
    const int rc = s->dark = light(s, 0, 0);
    if (rc && rc != LightNoChip) return ++s->tries < 10 ? 1000 : 60000;
    s->lit = nullptr;
    return 0;
}
#ifdef KERNEL
static void darkness(void *, wait_result_t) {
    Service &s = *gService;
    IOLockLock(s.lock);
    for (;;) {
        const unsigned ms = darken(&s);
        uint64_t end = 0;
        clock_interval_to_deadline(ms, 1000000, &end);
        if (ms) IOLockSleepDeadline(s.lock, &s.lit, end, THREAD_UNINT);
        else IOLockSleep(s.lock, &s.lit, THREAD_UNINT);
    }
}
#endif
void *asteroids_camera_memory(void) {return gCamera ? gCamera->memory : nullptr;}
// The plug-in's messages: a ring that the boot log empties. A line that is overwritten while it is read is lost, and no more.
void asteroids_camera_log(const char *text, size_t length) {
    Service *s = gService;
    if (!s) return;
    const uint32_t number = __atomic_fetch_add(&s->lines, 1, __ATOMIC_RELAXED);
    Line &l = s->line[number % kLines];
    __atomic_store_n(&l.number, 0, __ATOMIC_RELEASE);
    size_t n = 0;
    for (; n < length && n < sizeof l.text - 1 && text[n]; ++n) l.text[n] = text[n] < ' ' ? ' ' : text[n];
    l.text[n] = 0;
    __atomic_store_n(&l.number, number + 1, __ATOMIC_RELEASE);
}
int asteroids_camera_line(char *out, size_t cap) {
    Service *s = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (!s) return 0;
    const uint32_t end = __atomic_load_n(&s->lines, __ATOMIC_ACQUIRE);
    if (end - s->told > kLines) s->told = end - kLines;
    while (s->told != end) {
        const uint32_t number = ++s->told;
        const Line &l = s->line[(number - 1) % kLines];
        if (__atomic_load_n(&l.number, __ATOMIC_ACQUIRE) == number) return snprintf(out, cap, "[camera-log] %u %s", number, l.text);
    }
    return 0;
}

static bool beginService() {
    Service *s = IOMallocType(Service);
    if (!s || !(s->line = IONewZero(Line, kLines)) || !(s->lock = IOLockAlloc()) || !(allocate(CAMERA_MOST) || allocate(kSmall))) return false;
    s->latest = s->held = kNone;
    s->lit = s;
    __atomic_store_n(&gService, s, __ATOMIC_RELEASE);
#ifdef KERNEL
    thread_t thread = nullptr;
    if (kernel_thread_start(serve, nullptr, &thread) != KERN_SUCCESS) return false;
    thread_deallocate(thread);
    if (kernel_thread_start(darkness, nullptr, &thread) != KERN_SUCCESS) return false;
    thread_deallocate(thread);
    if (OSKextRegisterBoardClasses(g_kernel_kmod_info.name, asteroids_camera_static_init)) return false;
    asteroids_camera_publish();
#endif
    return true;
}
void asteroids_camera_probe(void) {
#ifdef KERNEL
    describe();
#endif
    unsigned level = 0;
    if (!PE_parse_boot_argn("camera", &level, sizeof level) || !level || level > CameraService || gCamera) return;
    Camera *c = IOMallocType(Camera);
    if (!c) return;
    c->level = level;
    __atomic_store_n(&gCamera, c, __ATOMIC_RELEASE);
    if (level == CameraService) {
        const bool ok = beginService();
        IOLog("[camera] service for iOS: %d, %u bytes a picture\n", ok, c->buffer);
        return;
    }
    thread_t thread = nullptr;
    if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
int asteroids_camera_row(unsigned index, char *out, size_t cap) {
    const Camera *c = __atomic_load_n(&gCamera, __ATOMIC_ACQUIRE);
    const Service *s = __atomic_load_n(&gService, __ATOMIC_ACQUIRE);
    if (!c || !s) return c ? camera_row(&c->state, index, out, cap) : 0;
    if (!index) return snprintf(out, cap, "[camera] service: wanted %d camera %u open %d starts %u err %d | frames %llu taken %llu slots %u %u %u exposure %u of %u | log %u | light %u mA, %u flashes, state %x %x: %d", s->owner != nullptr, s->which, s->open,
                                s->starts, s->error, s->number, s->taken, s->writing, s->latest, s->held, c->state.exposure, s->exposure, s->lines,
                                s->light.steady, s->flashes, s->light.state, s->light.faults, s->dark);
    return index < 4 ? camera_row(&c->state, index - 1, out, cap) : index < 7 && s->last.error ? camera_row(&s->last, index - 4, out, cap) : 0;
}
#ifndef KERNEL
unsigned asteroids_camera_turn(void) {return turn();}
unsigned asteroids_camera_darken(void) {return darken(gService);}
#endif
