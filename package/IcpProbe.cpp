// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the first start of the camera's image control processor (icp=N; board.toml has 7 for iOS; docs/camera.md). It runs a signed firmware that
// drives the two picture processors (IPE and BPS). This only asks whether it lives: 1 switches the block on, reads the processor's registers and
// asks the secure world whether it knows the firmware; 2 also loads the firmware, starts it, says hello (IcpWire.c) and stops it again; 3 has
// it send one small picture, made here, through BPS in between (IcpPicture.c); 4 also one of a camera's size. Once, icp-delay=N seconds (60)
// after the GPU, on a thread of its own, and only with camera=0: it shares the cameras' clocks and power, which CameraProbe.cpp would switch
// off under it.
// 7, with camera=6, is no test: the processor runs beside every camera that is open, and makes the preview's pictures with IPE (IcpColour.c) for
// iOS's capture plug-in (CameraService.h, AppleCameraDraw).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "AppsSmmuLock.h"
#include "ArmSmmu4K.h"
#include "ArmSmmu4KProgram.h"
#include "CameraHw.h"
#define KERNEL_CAMERA 1
#include "CameraService.h"
#include "IcpColour.h"
#include "IcpWire.h"
#include "QcomMdt.h"
#include "QcomScm.h"
#include "ShengScm.h"
#include "Sm8550AppsSmmu.h"
extern "C" int asteroids_video_rails(uint32_t level);   // AdspProbe.cpp: cx and mx at this level at least, and the bus clock MM1
extern "C" void thread_set_thread_name(thread_t, const char *);
extern "C" volatile int32_t native_gpu_addon_stage;
extern "C" int sheng_fw_open(const char *path, void **handle, uint64_t *size);
extern "C" int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
extern "C" void sheng_fw_close(void *handle);

namespace {
const char kFirmware[] = "/private/var/ngpu/firmware/icp/CAMERA_ICP.mbn";
constexpr uint32_t kPas = 33, kLevel = 256;                       // the firmware's number for the secure world; nominal
constexpr uint64_t kCarveout = 0x9eb00000, kCarveoutSize = 0x800000;   // outside the memory iOS has
// Of the devicetree's pairs of stream ID and mask, each ID once.
constexpr uint16_t kStreams[6] = {0x1840, 0x1860, 0x18c0, 0x18e0, 0x1820, 0x1900};
constexpr uint32_t kTablePages = 32;
constexpr size_t kShared = IcpMemory, kOrders = IcpOrders, kPixels = IcpPixels;
constexpr struct {uint64_t base, size;} kWindows[IcpRegions] = {{0x0ac01000, 0x400}, {0x0ac01800, 0x400}, {0x0ac04000, 0x1000}};
constexpr uint64_t kBps = 0x0ac2c000;
constexpr uint32_t kLiveOut = ASTEROIDS_CAMERA_DRAW_MOST, kLiveRoom = 0x1c00000;   // of the live pictures: in, out (12 million pixels) and what the hardware needs beside them
constexpr uint32_t kLooks[4] = {0, 0x44, 0x500, 0x50c};          // of BPS after an error: its command reader's version and interrupts, and its own

enum Step {StepNone, StepClocks, StepGate, StepRegisters, StepSecure, StepMemory, StepFirmware, StepHello, StepPicture, StepStop, StepDone};
struct Icp {
    unsigned level;
    int32_t step, error, stopped;                  // stopped: how the secure world took the end, 0 good
    int32_t scm, supported;                        // its last answer; whether it knows the firmware
    uint32_t gate[2];                              // its status before and after: opening, closing
    uint32_t kib, segments, relocatable, fault, faultAt, registers[4];
    volatile uint8_t *window[IcpRegions], *gcc, *cc, *smmu, *top;
    IOBufferMemoryDescriptor *memory;              // for good: the domain stays, too
    uint8_t *va;
    uint64_t pa;
    size_t shared;                                 // bytes of it before the tables: IcpMemory, then for a picture IcpOrders and IcpPixels
    ArmSmmu4KRange ranges[3];
    ArmSmmu4KConfig config;
    ArmSmmu4KResult tables;
    ArmSmmu4KContextConfig context;
    struct sm8550_apps_smmu_domain domain;
    bool routed;
    struct camera_state camera;
    struct icp_state state;
    struct icp_picture picture[2];                 // the small one, the one of a camera's size
    uint32_t bps[4];
    char words[800];                               // what the firmware logged, for the boot log; with a picture only since it began
    size_t said;
};
static_assert(sizeof(Icp) <= 16384, "IOMallocType");
// The live pictures. The lock is held while the processor starts, draws or stops.
struct Live {
    IOLock *lock;
    IOBufferMemoryDescriptor *memory;              // kLiveRoom bytes, shared with the plug-in: through the caches
    uint8_t *va;
    uint64_t pa;
    bool wanted, up, clocks;                       // a camera is open; the firmware runs; our clocks do
    unsigned starts, failures;
    int32_t error, step;                           // of the last failure
    struct icp_colour shape;
    struct icp_picture picture;                    // the session, as long as it has a handle
    uint32_t first[10], sessions, slowest, started;   // the first matrix's registers; and how long a picture and a start took, in ms
    uint64_t pictures, ms;
    struct icp_state last;                         // the firmware's, of the last failure
};
Icp *gIcp;
Live *gLive;

void barrier() {__asm__ volatile("dsb sy" ::: "memory");}
uint32_t load(const volatile uint8_t *at) {return *reinterpret_cast<const volatile uint32_t *>(at);}
void store(volatile uint8_t *at, uint32_t value) {barrier(); *reinterpret_cast<volatile uint32_t *>(at) = value; barrier();}
void clean(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    barrier();
}
volatile uint8_t *mapped(uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache, IOMemoryMap **keep = nullptr) {
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    if (keep) *keep = map;
    return map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
}
// The boot log is written every two seconds: what comes next may stop the phone, and then its name has to be there already.
void say(void *, const char *name) {if (gIcp->level == 7) return; IOLog("[icp] %s\n", name); IOSleep(5000);}
// Not between the firmware's start and its answers: its watchdog wants to hear from us within seconds.
void note(void *, const char *name) {if (gIcp->level == 7) return; IOLog("[icp] %s\n", name);}
void nap(void *, unsigned ms) {IOSleep(ms);}
void at(Step step, const char *name) {gIcp->step = step; say(nullptr, name);}

// ---- the clocks, by the camera's code ----
volatile uint8_t *cameraAt(uint32_t region, uint32_t offset) {return (region == CameraGcc ? gIcp->gcc : gIcp->cc) + offset;}
const camera_io kCamera = {{nullptr, [](void *, uint32_t region, uint32_t offset) {return load(cameraAt(region, offset));},
                            [](void *, uint32_t region, uint32_t offset, uint32_t value) {store(cameraAt(region, offset), value);},
                            [](void *, uint32_t us) {IODelay(us);}},
                           nullptr, nap, [](void *) {return asteroids_video_rails(kLevel);}, nullptr, nullptr, nullptr, nullptr, nullptr, say, nullptr};

// ---- the secure world ----
struct ScmResult {int64_t x0; uint64_t x1;};
ScmResult scm(uint32_t command, uint32_t arguments, uint64_t a, uint64_t b, uint64_t c) {
    ScmResult result = {-1, 0};
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        sheng_scm_lock();
        for (unsigned resumes = 0;;) {
            register uint64_t x0 __asm__("x0") = function, x1 __asm__("x1") = arguments, x2 __asm__("x2") = a, x3 __asm__("x3") = b,
                              x4 __asm__("x4") = c, x5 __asm__("x5") = 0, x6 __asm__("x6") = session, x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            result = {(int64_t)x0, x1};
            if ((int64_t)x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000) break;
            function = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        sheng_scm_unlock();
        if (result.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    gIcp->scm = result.x0 ? (int32_t)result.x0 : (int32_t)result.x1;
    return result;
}
bool good(const ScmResult &r) {return !r.x0 && !r.x1;}
int stop() {return good(scm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0)) ? 0 : -EIO;}

// ---- the firmware ----
int fileRead(void *file, uint64_t offset, void *to, size_t length) {return sheng_fw_read(file, offset, to, length);}
int place(const QcomMdtImage &image, void *file) {
    constexpr size_t kChunk = 256 * 1024;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *region = mapped(kCarveout, kCarveoutSize, kIOMapWriteCombineCache, &map);
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = region && bounce ? 0 : -ENOMEM;
    for (unsigned i = 0; !rc && i < image.count; ++i) {
        const QcomMdtSegment &s = image.segment[i];
        uint64_t offset = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image, i, kCarveout, kCarveoutSize, &offset) || s.file_size > s.memory_size) {rc = -EINVAL; break;}
        uint8_t *to = const_cast<uint8_t *>(region) + offset;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (sheng_fw_read(file, s.file_offset + done, bounce, n)) {rc = -EIO; break;}
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc) bzero(to + s.file_size, (size_t)(s.memory_size - s.file_size));
    }
    barrier();
    if (bounce) IOFreeData(bounce, kChunk);
    if (map) map->release();                       // before the secure world takes the memory away from us
    return rc;
}
// 0: it runs. With an error it does not, and the secure world has let go of it.
int start() {
    Icp &c = *gIcp;
    void *file = nullptr;
    uint64_t size = 0;
    if (sheng_fw_open(kFirmware, &file, &size)) return -ENOENT;
    c.kib = (uint32_t)(size >> 10);
    QcomMdtImage *image = IOMallocType(QcomMdtImage);
    IOBufferMemoryDescriptor *meta = nullptr;
    bool begun = false;
    int rc = qcom_mdt_parse(image, size, fileRead, file) || qcom_mdt_span(image) > kCarveoutSize ? -EINVAL : 0;
    c.segments = image->count;
    c.relocatable = image->relocatable;
    const uint64_t bytes = rc ? 0 : qcom_mdt_metadata_size(image);
    if (!rc) {
        meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut |
            (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes, 0xfffffffffffff000ull);
        if (!meta) rc = -ENOMEM;
        else if (meta->prepare() != kIOReturnSuccess) {OSSafeReleaseNULL(meta); rc = -ENOMEM;}
    }
    if (!rc) {
        uint8_t *va = static_cast<uint8_t *>(meta->getBytesNoCopy());
        if (qcom_mdt_metadata(image, fileRead, file, va, bytes)) rc = -EIO;
        else clean(va, bytes);
    }
    if (!rc) {
        say(nullptr, "the secure world gets the header");
        begun = good(scm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), kPas, meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone), 0));
        if (!begun) rc = -EACCES;
    }
    if (!rc) say(nullptr, "and the place");
    if (!rc && image->relocatable && !good(scm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), kPas, kCarveout, qcom_mdt_span(image)))) rc = -EACCES;
    if (!rc) {say(nullptr, "the firmware is copied"); rc = place(*image, file);}
    if (!rc) say(nullptr, "the secure world checks it and starts the processor");
    if (!rc && !good(scm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0))) rc = -EACCES;
    if (rc && begun) {
        const int32_t why = c.scm;
        c.stopped = stop();
        c.scm = why;
    }
    if (meta) {meta->complete(); meta->release();}
    IOFreeType(image, QcomMdtImage);
    sheng_fw_close(file);
    return rc;
}

// ---- the memory both see: the processor's streams reach this and nothing else ----
uint32_t smmuRead(void *, uint32_t offset) {return load(gIcp->smmu + offset);}
void smmuWrite(void *, uint32_t offset, uint32_t value) {store(gIcp->smmu + offset, value);}
const ArmSmmu4KIo kIo = {nullptr, (size_t)SM8550_APPS_SMMU_SIZE,
    [](void *, size_t offset, uint32_t *value) {*value = load(gIcp->smmu + offset); return 0;},
    [](void *, size_t offset, uint64_t *value) {*value = *reinterpret_cast<volatile uint64_t *>(gIcp->smmu + offset); return 0;},
    [](void *, size_t offset, uint32_t value) {store(gIcp->smmu + offset, value); return 0;},
    [](void *, size_t offset, uint64_t value) {barrier(); *reinterpret_cast<volatile uint64_t *>(gIcp->smmu + offset) = value; barrier(); return 0;},
    [](void *) {barrier(); return 0;}};
bool allocate() {                                  // early, while there is memory in one piece
    Icp &c = *gIcp;
    const bool live = c.level == 7;
    c.shared = kShared + (live ? kOrders : c.level > 2 ? kOrders + kPixels : 0);
    const size_t bytes = c.shared + kTablePages * 4096;
    c.memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes, 0xffffff000ull);
    if (!c.memory || c.memory->prepare() != kIOReturnSuccess) return false;
    uint8_t *cached = static_cast<uint8_t *>(c.memory->getBytesNoCopy());
    bzero(cached, bytes);
    clean(cached, bytes);
    IOByteCount length = 0;
    c.pa = c.memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!c.pa || c.pa & 4095 || length < bytes) return false;
    // From here on only through this uncached mapping.
    return (c.va = const_cast<uint8_t *>(mapped(c.pa, bytes, kIOMapWriteCombineCache))) != nullptr;
}
int route() {
    Icp &c = *gIcp;
    static const uint8_t oas[6] = {32, 36, 40, 42, 44, 48};
    if (!c.smmu && !(c.smmu = mapped(SM8550_APPS_SMMU_BASE, SM8550_APPS_SMMU_SIZE))) return -ENOMEM;
    AppsSmmuLock guard;
    if (!guard.ready()) return -EBUSY;
    const sm8550_apps_smmu_io io = {nullptr, smmuRead, smmuWrite};
    int rc = sm8550_apps_smmu_pick(&io, kStreams, sizeof kStreams / sizeof *kStreams, &c.domain);
    if (rc) return rc;
    const unsigned code = c.domain.id2 >> 4 & 15;
    if (code > 5) return -ENOTSUP;
    size_t count = 0;                              // in the order of the addresses the hardware sees
    const auto add = [&](uint64_t iova, uint64_t from, uint64_t size) {c.ranges[count++] = {iova, c.pa + from, size, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};};
    if (c.level > 2) add(ICP_ORDERS, kShared, kOrders);
    add(ICP_UNCACHED, 0, kShared);
    if (gLive) c.ranges[count++] = {ICP_PIXELS, gLive->pa, kLiveRoom, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 2};
    else if (c.level > 2) add(ICP_PIXELS, kShared + kOrders, kPixels);
    c.config = {32, oas[code], c.pa + c.shared, (c.shared + (gLive ? kLiveRoom : 0)) / 4096};
    if ((rc = ArmSmmu4KBuild(&c.config, c.ranges, count, reinterpret_cast<uint64_t *>(c.va + c.shared), kTablePages, &c.tables))) return -1000 - rc;
    barrier();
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
void faults() {
    Icp &c = *gIcp;
    if (!c.routed) return;
    const volatile uint8_t *bank = c.smmu + (c.domain.pages + c.domain.bank) * 4096;
    c.fault = load(bank + 0x58) & 0xc00001fe;
    c.faultAt = c.fault ? load(bank + 0x60) : 0;
}

// ---- the test ----
const icp_io &wire() {
    static const icp_io io = {nullptr, [](void *, uint32_t region, uint32_t offset) {return load(gIcp->window[region] + offset);},
        [](void *, uint32_t region, uint32_t offset, uint32_t value) {store(gIcp->window[region] + offset, value);}, nap, note,
        [](void *, const char *text) {
            Icp &c = *gIcp;
            if (c.level == 7 && (strnstr(text, "CAMERAICP_SUCCESS", 200) || (!strnstr(text, "rror", 200) && !strnstr(text, "violation", 200) && !strnstr(text, "CICP_FW_E", 200)))) return;
            IOLog("[icp-log] %s\n", text);
            for (; *text && c.said + 3 < sizeof c.words; ++text) c.words[c.said++] = *text;
            if (c.said + 3 < sizeof c.words) {c.words[c.said++] = ' '; c.words[c.said++] = '|';}
        }, nullptr};
    return io;
}
volatile uint32_t *memoryAt(size_t from) {return reinterpret_cast<volatile uint32_t *>(gIcp->va + from);}
int test() {
    Icp &c = *gIcp;
    at(StepClocks, "the camera block's power and clocks");
    int rc = camera_processor_on(&kCamera, &c.camera);
    if (rc) return rc;
    at(StepGate, "the gate of the camera's bus");
    rc = icp_gate(reinterpret_cast<volatile uint32_t *>(c.top), true, nap, &c.gate[0]);
    IOLog("[icp] gate %x: %d\n", c.gate[0], rc);
    if (rc) return rc;
    at(StepRegisters, "the processor's registers");
    static const struct {uint32_t region, offset; const char *name;} looks[4] = {{IcpIrq, IcpIrqStatus, "interrupt status"}, {IcpIrq, IcpFault, "fault"},
        {IcpCsr, ICP_GP(IcpGpVersion), "version"}, {IcpCsr, ICP_GP(IcpGpReady), "ready"}};
    for (unsigned i = 0; i < 4; ++i) {
        say(nullptr, looks[i].name);
        c.registers[i] = load(c.window[looks[i].region] + looks[i].offset);
        IOLog("[icp] it is %x\n", c.registers[i]);
    }
    at(StepSecure, "does the secure world know the firmware");
    const ScmResult known = scm(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, 0, 0, 0), kPas, 0, 0);
    c.supported = known.x0 ? -1 : (int32_t)known.x1;
    if (c.supported != 1) return -ENOTSUP;
    if (c.level < 2) return 0;
    at(StepMemory, "the memory both see");
    if (!c.va) return -ENOMEM;
    icp_io io = wire();
    io.memory = reinterpret_cast<volatile uint32_t *>(c.va);
    if ((rc = route())) return rc;
    icp_prepare(&io);
    barrier();
    at(StepFirmware, "the firmware");
    if ((rc = start())) return rc;
    c.step = StepHello;
    note(nullptr, "hello");
    rc = icp_hello(&io, &c.state);
    faults();
    IOLog("[icp] hello: %d, step %d, ready %x, fault %x at %x, crash '%s'\n", rc, c.state.step, c.state.ready, c.fault, c.faultAt, c.state.crash);
    if (!rc && c.level > 2) {
        c.step = StepPicture;
        for (unsigned i = 0; !rc && i < (c.level == 4 ? 2 : 1); ++i) {
            const struct icp_picture &p = c.picture[i];
            bzero(c.words, sizeof c.words);
            c.said = 0;
            rc = icp_picture(&io, &c.state, memoryAt(kShared), memoryAt(kShared + kOrders), i ? &icp_full : &icp_small, &c.picture[i]);
            faults();
            IOLog("[icp] picture %u: %d, step %d, answer %x result %x, %u right, fault %x at %x\n", i, rc, p.step, p.answer, p.result, p.equal, c.fault, c.faultAt);
        }
        if (rc) {
            say(nullptr, "what the picture processor says");
            const volatile uint8_t *bps = mapped(kBps, 0x1000);
            for (unsigned i = 0; bps && i < 4; ++i) c.bps[i] = load(bps + kLooks[i]);
        }
    }
    const int32_t reached = c.step;
    at(StepStop, "the processor stops");
    c.stopped = stop();
    if (rc) c.step = reached;
    return rc;
}

// ---- live ----
// hal/CameraPicture.h's picture_curve(), at every 16th of 1024: 1023 * (v < .018 ? 4.5 v : 1.099 v^.45 - .099).
constexpr uint16_t kCurve[65] = {0, 72, 135, 183, 222, 256, 286, 314, 340, 364, 387, 408, 428, 448, 466, 484, 501, 518, 534, 550, 565, 580, 594, 608, 622, 636, 649, 661, 674, 686, 699, 710, 722, 734, 745, 756, 767, 778, 788, 799, 809, 819, 829, 839, 849, 859, 868, 878, 887, 896, 905, 914, 923, 932, 941, 949, 958, 966, 975, 983, 991, 999, 1008, 1016, 1023};
struct CurveWords {uint32_t word[256];};
// 256 values of 10 bits for each colour, and how far it is to the next. Black is entry 192, and each is 16 further; what the others are for is not known.
constexpr CurveWords curveWords() {
    CurveWords w = {};
    for (unsigned i = 0; i < 64; ++i) w.word[192 + i] = kCurve[i] | (uint32_t)(kCurve[i + 1] - kCurve[i]) << 10;
    return w;
}
constexpr CurveWords kCurveWords = curveWords();
uint64_t msSince(uint64_t from) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - from, &ns);
    return ns / 1000000;
}
icp_io linked() {
    icp_io io = wire();
    io.memory = reinterpret_cast<volatile uint32_t *>(gIcp->va);
    return io;
}
// Locked, these two.
void lower() {
    Icp &c = *gIcp;
    Live &l = *gLive;
    const icp_io io = linked();
    if (l.up && l.picture.handle) icp_colour_close(&io, &c.state, &l.shape, &l.picture);
    l.picture = {};
    if (l.up) c.stopped = stop();
    l.up = false;
    if (l.clocks) {
        icp_gate(reinterpret_cast<volatile uint32_t *>(c.top), false, nap, &c.gate[1]);
        camera_processor_leave(&kCamera);
    }
    l.clocks = false;
}
void failed(int rc, int step) {
    Icp &c = *gIcp;
    Live &l = *gLive;
    faults();
    c.state.error = rc;
    l.error = rc;
    l.step = step;
    l.last = c.state;
    ++l.failures;
    IOLog("[icp] live: %d at %d, answer %x result %x, fault %x at %x, crash '%s'\n", rc, step, l.picture.answer, l.picture.result, c.fault, c.faultAt, c.state.crash);
    lower();
}
int raise() {
    Icp &c = *gIcp;
    Live &l = *gLive;
    const uint64_t begun = mach_absolute_time();
    ++l.starts;
    l.clocks = true;
    c.step = StepClocks;
    int rc = camera_processor_join(&kCamera, &c.camera);
    if (!rc) {c.step = StepGate; rc = icp_gate(reinterpret_cast<volatile uint32_t *>(c.top), true, nap, &c.gate[0]);}
    if (!rc && !camera_processor_speed(&kCamera, true)) rc = -61;
    if (!rc && !c.routed) {c.step = StepMemory; rc = route();}
    if (rc) return rc;
    const icp_io io = linked();
    bzero(c.va, kShared);
    c.state = {};
    icp_prepare(&io);
    barrier();
    c.step = StepFirmware;
    if ((rc = start())) return rc;
    l.up = true;
    c.step = StepHello;
    if ((rc = icp_hello(&io, &c.state))) return rc;
    c.step = StepDone;
    l.started = (uint32_t)msSince(begun);
    return 0;
}
void live(void *, wait_result_t) {
    Live &l = *gLive;
    thread_set_thread_name(current_thread(), "camera-colour");
    IOLockLock(l.lock);
    for (;;) {
        if (l.wanted && !l.up && l.failures < 3) {
            const int rc = raise();
            if (rc) failed(rc, 100 + gIcp->step);
        } else IOLockSleep(l.lock, &l.wanted, THREAD_UNINT);
    }
}
int drawn(const struct asteroids_camera_drawing &ask, uint64_t out[4]) {
    Icp &c = *gIcp;
    Live &l = *gLive;
    struct icp_colour shape = {};
    shape.width = ask.width; shape.height = ask.height;
    shape.out_width = ask.out_width; shape.out_height = ask.out_height;
    shape.stride = (ask.out_width + 63) & ~63u;
    shape.in_stride = ask.width * 2;
    shape.format = IcpBayer12;
    shape.window = {ask.left, ask.top, ask.across, ask.down};
    shape.out_at = kLiveOut;
    shape.room = kLiveRoom;
    if (!ask.width || ask.width > 4096 || !ask.height || ask.height > 4096 || ask.width * 2 * ask.height > kLiveOut || !ask.out_width || ask.out_width > 4096 || !ask.out_height ||
        ask.out_height > 4096 || !ask.across) return -EINVAL;
    const icp_io io = linked();
    volatile uint32_t *orders = memoryAt(kShared);
    const uint64_t begun = mach_absolute_time();
    if (l.picture.handle && !icp_colour_same(&l.shape, &shape)) {
        icp_colour_close(&io, &c.state, &l.shape, &l.picture);
        l.picture = {};
    }
    int rc = 0;
    if (!l.picture.handle) {
        l.shape = shape;
        ++l.sessions;
        if ((rc = icp_colour_open(&io, &c.state, orders, &shape, &l.picture))) {
            if (rc == -22) {l.picture = {}; return -EINVAL;}
            failed(rc, l.picture.step);
            return rc;
        }
    }
    // A row is what one colour of the raw picture gives to each of the three; both go green, blue, red. 1024 for one is what unit 3 means.
    static const uint8_t from[3] = {1, 2, 0};
    for (unsigned y = 0; y < 3; ++y) {
        const auto gives = [&](unsigned x) {return (uint32_t)ask.colours[from[x]][from[y]] & 0x1fff;};
        l.first[2 * y] = gives(0) | gives(1) << 16;
        l.first[2 * y + 1] = gives(2);
        l.first[6 + y] = 0;
    }
    l.first[9] = 3;
    struct icp_matrix matrix;
    memcpy(matrix.by, ask.matrix, sizeof matrix.by);
    memcpy(matrix.add, ask.add, sizeof matrix.add);
    static const struct icp_setting on[2] = {{0x1780, 1}, {0x1784, 1}};
    const uint32_t *words = kCurveWords.word;
    const struct icp_run runs[4] = {{0x4a68, 10, l.first, 0}, {0x4c08, 256, words, 1}, {0x4c08, 256, words, 2}, {0x4c08, 256, words, 3}};
    const struct icp_recipe recipe = {on, ask.curve ? 2u : 1u, runs, ask.curve ? 4u : 1u};
    clean(l.va, ask.width * 2 * ask.height);
    rc = icp_colour_next(&io, &c.state, orders, &shape, &matrix, &recipe, &l.picture);
    if (rc == -22) return -EINVAL;
    if (rc) {failed(rc, l.picture.step); return rc;}
    // What the processor read ahead of these lines is older than the picture.
    clean(l.va + kLiveOut, icp_colour_end(&shape) - kLiveOut);
    const uint32_t ms = (uint32_t)msSince(begun);
    ++l.pictures;
    l.ms += ms;
    if (ms > l.slowest) l.slowest = ms;
    out[0] = icp_colour_from(&shape);
    out[1] = icp_colour_at(&shape);
    out[2] = shape.stride;
    out[3] = ms;
    return 0;
}
bool beginLive() {
    Live *l = IOMallocType(Live);
    if (!l || !(l->lock = IOLockAlloc())) return false;
    l->memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous | (IOOptionBits)kIOMemoryKernelUserShared, kLiveRoom, 0xffffff000ull);
    if (!l->memory || l->memory->prepare() != kIOReturnSuccess) return false;
    l->va = static_cast<uint8_t *>(l->memory->getBytesNoCopy());
    bzero(l->va, kLiveRoom);
    clean(l->va, kLiveRoom);
    IOByteCount length = 0;
    l->pa = l->memory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!l->pa || l->pa & 4095 || length < kLiveRoom) return false;
    gLive = l;
    if (allocate()) return true;
    gLive = nullptr;
    return false;
}
bool windows() {
    Icp &c = *gIcp;
    bool ok = (c.gcc = mapped(0x00100000, 0x27000)) && (c.cc = mapped(0x0adb0000, 0x40000)) && (c.top = mapped(ICP_TOP, 0x1000));
    for (unsigned i = 0; ok && i < IcpRegions; ++i) ok = (c.window[i] = mapped(kWindows[i].base, kWindows[i].size)) != nullptr;
    return ok;
}
void run(void *, wait_result_t) {
    Icp &c = *gIcp;
    unsigned wait = 60;
    PE_parse_boot_argn("icp-delay", &wait, sizeof wait);
    thread_set_thread_name(current_thread(), "icp-start");
    while (native_gpu_addon_stage < 1) IOSleep(1000);
    IOSleep(wait * 1000);
    c.error = windows() ? test() : -ENOMEM;
    // A processor that could not be stopped keeps its clocks: without them the secure world might wait for it for ever.
    if (!c.stopped) {
        if (c.step >= StepGate) {
            say(nullptr, "the gate closes");
            const int rc = icp_gate(reinterpret_cast<volatile uint32_t *>(c.top), false, nap, &c.gate[1]);
            IOLog("[icp] gate %x: %d\n", c.gate[1], rc);
        }
        say(nullptr, "the clocks go off");
        camera_processor_off(&kCamera, &c.camera);
    }
    if (!c.error && !c.stopped) c.step = StepDone;
    IOLog("[icp] end: step %d error %d, stop %d\n", c.step, c.error, c.stopped);
    thread_terminate(current_thread());
}
}  // namespace

extern "C" void asteroids_icp_probe(void) {
    unsigned level = 0, camera = 0;
    if (!PE_parse_boot_argn("icp", &level, sizeof level) || !level || (level > 4 && level != 7) || gIcp) return;
    PE_parse_boot_argn("camera", &camera, sizeof camera);
    if (level == 7 ? camera != 6 : camera) {IOLog("[icp] %u: not with camera=%u\n", level, camera); return;}
    Icp *c = IOMallocType(Icp);
    if (!c) return;
    c->level = level;
    __atomic_store_n(&gIcp, c, __ATOMIC_RELEASE);
    thread_t thread = nullptr;
    if (level == 7) {
        const bool ok = windows() && beginLive() && kernel_thread_start(live, nullptr, &thread) == KERN_SUCCESS;
        IOLog("[icp] beside the cameras: %d\n", ok);
        if (!ok) {gLive = nullptr; return;}
        thread_deallocate(thread);
        return;
    }
    if (level > 1 && !allocate()) c->va = nullptr;
    if (kernel_thread_start(run, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
extern "C" void asteroids_icp_join(void) {
    Live *l = gLive;
    if (!l) return;
    IOLockLock(l->lock);
    l->wanted = true;
    IOLockWakeup(l->lock, &l->wanted, false);
    IOLockUnlock(l->lock);
}
extern "C" void asteroids_icp_leave(void) {
    Live *l = gLive;
    if (!l) return;
    IOLockLock(l->lock);
    l->wanted = false;
    lower();
    IOLockUnlock(l->lock);
}
extern "C" int asteroids_icp_draw(const struct asteroids_camera_drawing *ask, uint64_t out[4]) {
    Live *l = gLive;
    if (!l) return -ENXIO;
    if (!IOLockTryLock(l->lock)) return -EBUSY;    // it starts: the caller draws himself meanwhile
    const int rc = l->up ? drawn(*ask, out) : -EAGAIN;
    IOLockWakeup(l->lock, &l->wanted, false);      // after a failure: once more
    IOLockUnlock(l->lock);
    return rc;
}
extern "C" void *asteroids_icp_memory(void) {return gLive ? gLive->memory : nullptr;}
extern "C" int asteroids_icp_row(unsigned index, char *out, size_t cap) {
    const Icp *c = __atomic_load_n(&gIcp, __ATOMIC_ACQUIRE);
    if (!c) return 0;
    const icp_state &s = c->state;
    if (const Live *l = gLive) {
        if (!index) return snprintf(out, cap, "[icp] live: wanted %d up %d starts %u in %u ms, sessions %u, pictures %llu, %llu ms, at most %u | failures %u: %d at %d | gate %x %x stop %d scm %x fault %x at %x",
                                    l->wanted, l->up, l->starts, l->started, l->sessions, l->pictures, l->pictures ? l->ms / l->pictures : 0, l->slowest, l->failures, l->error, l->step,
                                    c->gate[0], c->gate[1], c->stopped, c->scm, c->fault, c->faultAt);
        if (index > 1 || !l->failures) return 0;
        const icp_state &f = l->last;
        return snprintf(out, cap, "[icp] then: ready %x messages %u log %u odd %x irq %x pfault %x read %u bites %u crash '%s' | said %.300s", f.ready, f.messages, f.logs, f.odd, f.irq, f.fault, f.taken, f.bites, f.crash, c->words);
    }
    if (index > 2 && c->level < 3) index += 3;                // no picture
    else if (index > 4 && c->level < 4) ++index;              // no second one
    switch (index) {
    case 0:
        return snprintf(out, cap, "[icp] %u st=%d err=%d stop %d | clocks st=%d err=%d at %x: %x stopped %x gdsc %x gate %x %x | regs %x %x %x %x | secure: knows %d last %x | file %u KiB, %u parts, "
                        "movable %u | streams %d bank %u fault %x at %x", c->level, c->step, c->error, c->stopped, c->camera.step, c->camera.error, c->camera.at, c->camera.value,
                        c->camera.stopped, c->camera.gdsc, c->gate[0], c->gate[1], c->registers[0], c->registers[1], c->registers[2], c->registers[3], c->supported, c->scm, c->kib, c->segments, c->relocatable, c->routed,
                        c->domain.bank, c->fault, c->faultAt);
    case 1:
        return snprintf(out, cap, "[icp] hello st=%d err=%d ready %x after %u ms, firmware %x | interface %x device %x processors %u hw %x %x %x %x result %x | irq %x pfault %x messages %u log %u odd %x",
                        s.step, s.error, s.ready, s.waited, s.version, s.interface_version, s.device, s.processors, s.hardware[0], s.hardware[1], s.hardware[2], s.hardware[3], s.result, s.irq,
                        s.fault, s.messages, s.logs, s.odd);
    case 2: return snprintf(out, cap, "[icp] said %u: %.400s", s.logs, c->words);
    case 3: return snprintf(out, cap, "[icp] and: %s", c->said > 400 ? c->words + 400 : "");
    case 4:
    case 5: {
        const struct icp_picture &p = c->picture[index - 4];
        const struct icp_shape &shape = index == 4 ? icp_small : icp_full;
        return snprintf(out, cap, "[icp] picture %ux%u st=%d err=%d closed %d after %u ms | handle %x answer %x result %x wants %u and %u bytes | right %u of %u, written %u words, apart %u, "
                        "first %x is %x not %x, outside %u | bps %x %x %x %x", shape.width, shape.height, p.step, p.error, p.closed, p.waited, p.handle, p.answer, p.result, p.commands, p.scratch, p.equal,
                        shape.width * shape.height, p.written, p.apart, p.first, p.got, p.want, p.outside, c->bps[0], c->bps[1], c->bps[2], c->bps[3]);
    }
    case 6:
        if (!s.error && !c->picture[0].error && !c->picture[1].error) return 0;
        return snprintf(out, cap, "[icp] crash '%s' read %u gp %x %x %x %x %x %x %x %x %x %x %x %x", s.crash, s.taken, s.gp[0], s.gp[1], s.gp[2], s.gp[3], s.gp[4], s.gp[5], s.gp[6], s.gp[7], s.gp[8], s.gp[9],
                        s.gp[10], s.gp[23]);
    default: return 0;
    }
}
