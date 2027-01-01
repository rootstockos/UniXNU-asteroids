/* SPDX-License-Identifier: GPL-2.0-only */
/* Full-stack ASan+UBSan host test linking real IrisBuffers + IrisHfi + IrisSession + IrisMedia + VtHost
 * against a simulated SM8550 Iris HFI Gen2 VPU firmware and simulated IOSurfaceRootUserClient.
 * Exercises:
 *   - AV1 decode (8-bit NV12 & 10-bit P010, av1C configOBUs dedup, OPSC props, NOSHOW recycle, decode order)
 *   - VP9 decode (8-bit NV12 & 10-bit P010, vpcC, 32-align, NOSHOW recycle)
 *   - H.264 decode (avcC Annex-B conversion, NV12, drain/resume)
 *   - HEVC decode (8-bit & 10-bit hvcC, HFI_PROP_TIER preserved, P010/NV12)
 *   - IrisMedia iris-encoder direct tests (H.264 portrait stride alignment, HEVC, controls, EncCmdStop/Start, STOP pause)
 *   - VtHost H.264 encode roundtrip (encs, +enc, esup, ecop, eset, esta, Epba, efrm, ForceKeyFrame, multi-chunk Eemt, avcC, efin, LRU SurfaceRelease, einv, -enc)
 *   - VtHost HEVC encode roundtrip (+enc, esta, efrm with Annex-B EPB SPS, hvcC general_level_idc check, ecfr, einv, -enc) */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "QcomIrisDevice.h"
#include "IrisMedia.h"
#include "VtWire.h"
extern "C" {
#include "QcomIrisCore.h"
#include "QcomIrisHfi.h"
#include "QcomIrisSession.h"
#include "QcomIrisBuffers.h"
}

using namespace vtwire;

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "vthost_host: FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); fflush(stderr); abort(); } } while (0)

extern "C" {
void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid);
bool vt_host_available(void);
void vt_host_client_close(void *host);
int vt_host_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount);
extern bool vt_host_tiles_broken;
extern volatile uint32_t vt_host_sessions, vt_host_frames_in, vt_host_frames_out, vt_host_errors;
extern volatile uint32_t iris_media_stats[14];
}

/* ---- XNU / IOKit kernel stubs ---- */
task_t kernel_task = reinterpret_cast<task_t>(0x1);
task_t current_task(void) { return reinterpret_cast<task_t>(0x2); }
extern "C" int proc_selfpid(void) { return 4242; }
extern "C" ipc_space_t get_task_ipcspace(task_t) { return reinterpret_cast<ipc_space_t>(0x3); }
extern "C" kern_return_t mach_port_deallocate(ipc_space_t, mach_port_name_t) { return 0; }

bool PE_parse_boot_argn(const char *arg, void *ptr, int max_len) {
    if (!strcmp(arg, "vt-direct") && max_len >= 4) {
        /* Copy mode exercises cache flushes + NV12/P010 pixel copies explicitly. */
        int v = 0;
        memcpy(ptr, &v, 4);
        return true;
    }
    if (!strcmp(arg, "vt-encode") && max_len >= 4) {
        const int v = getenv("VT_ENCODE") ? atoi(getenv("VT_ENCODE")) : 3;
        memcpy(ptr, &v, 4);
        return true;
    }
    return false;
}

/* ---- Simulated IOSurfaceRoot & IOSurfaceRootUserClient ---- */
struct FakeSurface {
    uint32_t id;
    uint32_t format;
    uint32_t width, height;
    uint32_t stride;
    uint32_t plane0Off, plane1Off;
    uint8_t *mem;
    size_t size;
    bool requirePort;
    int refCount;
    bool ownerGone = false;     /* iOS 27: a client of the process that closes takes the owner off all the process's surfaces */
    bool ownerOnly = false;     /* one iOS looks up by a port for its owner alone */
};

static std::mutex gSurfMu;
static std::map<uint32_t, FakeSurface> gSurfaces;
static std::atomic<uint32_t> gSurfaceReleases{0};
static std::atomic<uint32_t> gSurfaceClientCloses{0};

static FakeSurface *createSurface(uint32_t id, uint32_t format, uint32_t w, uint32_t h, bool requirePort = false) {
    const uint32_t bpp = (format == cc("x420") || format == cc("xf20")) ? 2 : 1;
    const uint32_t stride = ((w * bpp) + 255u) & ~255u;
    const uint32_t hAlign = (h + 31u) & ~31u;
    const uint32_t p0 = 4096;
    const uint32_t p1 = p0 + stride * hAlign;
    const size_t total = ((p1 + stride * (hAlign / 2)) + 4095u) & ~size_t(4095);
    void *mem = nullptr;
    CHECK(posix_memalign(&mem, 4096, total) == 0);
    memset(mem, 0, total);
    FakeSurface s{id, format, w, h, stride, p0, p1, static_cast<uint8_t *>(mem), total, requirePort, 0};
    std::lock_guard<std::mutex> lk(gSurfMu);
    gSurfaces[id] = s;
    return &gSurfaces[id];
}

static void destroyAllSurfaces() {
    std::lock_guard<std::mutex> lk(gSurfMu);
    for (auto &kv : gSurfaces) free(kv.second.mem);
    gSurfaces.clear();
}

static void fillLockResult(const FakeSurface &s, void *out) {
    uint8_t *r = static_cast<uint8_t *>(out);
    memset(r, 0, 0xc68);
    auto put64 = [&](uint32_t off, uint64_t v) { memcpy(r + off, &v, 8); };
    auto put32 = [&](uint32_t off, uint32_t v) { memcpy(r + off, &v, 4); };
    put64(0x00, uint64_t(uintptr_t(s.mem)));
    put32(0x18, s.id);
    put64(0x20, s.size);
    put32(0x48, s.format);
    put32(0x58, 2);
    put64(0x88 + 0x00, s.width);
    put64(0x88 + 0x08, s.height);
    put64(0x88 + 0x18, s.plane0Off);
    put64(0x88 + 0x20, s.stride);
    put64(0x88 + 0x98 + 0x00, s.width / 2);
    put64(0x88 + 0x98 + 0x08, s.height / 2);
    put64(0x88 + 0x98 + 0x18, s.plane1Off);
    put64(0x88 + 0x98 + 0x20, s.stride);
}

class FakeSurfaceClient : public IOUserClient2022 {
public:
    bool isHolder = false;
    std::map<uint32_t, int> held, forgotten;
    OSString creator;
    FakeSurfaceClient(bool holder = false) : isHolder(holder) { creator.str = "pid 4242, test"; }
    const OSMetaClass *getMetaClass() const override {
        static const OSMetaClass m{"IOSurfaceRootUserClient"};
        return &m;
    }
    OSObject *getProperty(const char *k) const override {
        if (isHolder && !strcmp(k, kIOUserClientCreatorKey)) return const_cast<OSString *>(&creator);
        return nullptr;
    }
    IOReturn clientClose() override {
        std::lock_guard<std::mutex> lk(gSurfMu);
        for (auto &kv : gSurfaces) kv.second.ownerGone = true;
        gSurfaceClientCloses.fetch_add(1);
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArgumentsOpaque *opaque) override {
        auto *a = reinterpret_cast<IOExternalMethodArguments *>(opaque);
        std::lock_guard<std::mutex> lk(gSurfMu);
        if (selector == 0x35) { /* SurfaceForget: the first of iOS 27.0.1's two steps */
            uint32_t id = uint32_t(a->scalarInput[0]);
            if (!held[id]) return kIOReturnBadArgument;
            --held[id];
            ++forgotten[id];
            return kIOReturnSuccess;
        }
        if (selector == 1) { /* SurfaceRelease */
            uint32_t id = uint32_t(a->scalarInput[0]);
            auto it = gSurfaces.find(id);
            if (it != gSurfaces.end() && forgotten[id]) {
                --forgotten[id];
                it->second.refCount--;
                gSurfaceReleases.fetch_add(1);
                return kIOReturnSuccess;
            }
            return kIOReturnBadArgument;
        }
        if (selector == 4) { /* SurfaceLookup */
            uint32_t id = uint32_t(a->scalarInput[0]);
            auto it = gSurfaces.find(id);
            if (it == gSurfaces.end()) return kIOReturnBadArgument;
            if (it->second.requirePort) return kIOReturnNotPermitted;
            if (it->second.ownerGone || held[id]) return kIOReturnBadArgument;   /* as iOS 27.0.1 answers both */
            ++held[id];
            it->second.refCount++;
            fillLockResult(it->second, a->structureOutput);
            return kIOReturnSuccess;
        }
        if (selector == 0x23) { /* SurfaceCreatePort */
            uint32_t id = uint32_t(a->scalarInput[0]);
            if (gSurfaces.find(id) == gSurfaces.end()) return kIOReturnBadArgument;
            a->scalarOutput[0] = 0x10000u + id;
            return kIOReturnSuccess;
        }
        if (selector == 0x22) { /* SurfaceLookupFromPort */
            uint32_t port = uint32_t(a->scalarInput[0]);
            uint32_t id = port >= 0x10000u ? port - 0x10000u : 0;
            auto it = gSurfaces.find(id);
            if (it == gSurfaces.end() || (it->second.ownerOnly && it->second.ownerGone)) return kIOReturnBadArgument;
            ++held[id];
            it->second.refCount++;
            fillLockResult(it->second, a->structureOutput);
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    }
};

class FakeClientIterator : public OSIterator {
public:
    FakeSurfaceClient *holder;
    bool done = false;
    explicit FakeClientIterator(FakeSurfaceClient *h) : holder(h) {}
    OSObject *getNextObject() override {
        if (done) return nullptr;
        done = true;
        return holder;
    }
};

class FakeSurfaceRoot : public IOService {
public:
    FakeSurfaceClient holder{true};
    IOReturn newUserClient(task_t, task_t, uint32_t, OSDictionary *, IOUserClient **out) override {
        *out = new FakeSurfaceClient(false);
        return kIOReturnSuccess;
    }
    OSIterator *getClientIterator() override { return new FakeClientIterator(&holder); }
};

static FakeSurfaceRoot *gSurfaceRoot;
OSDictionary *IOService::serviceMatching(const char *) { return new OSDictionary(); }
IOService *IOService::waitForMatchingService(OSDictionary *, uint64_t) {
    if (!gSurfaceRoot) gSurfaceRoot = new FakeSurfaceRoot();
    gSurfaceRoot->retain();
    return gSurfaceRoot;
}

/* ---- Simulated SM8550 Iris HFI Gen2 VPU3 firmware + QcomIrisDevice ---- */
struct MappedBuf {
    uint32_t iova;
    uint8_t *cpu;
    uint32_t bytes;
    IOMemoryDescriptor *desc;
};

struct FwBuf {
    uint32_t index;
    uint64_t addr;
    uint32_t size;
    uint32_t data_size;
    uint64_t timestamp;
};

struct FwSession {
    uint32_t id = 0;
    uint32_t codec = 0;
    bool encoder = false;
    bool inputStarted = false, outputStarted = false;
    bool sentSettingsChange = false;
    bool decodeOrder = false;
    bool sawPartialBuf = false, sawNonComvBuf = false, sawUbwcProp = false;
    bool sawFilmGrainOpsc = false, sawSuperBlockOpsc = false;
    uint32_t sawTierVal = 99;
    uint32_t sawBitrate = 0, sawGop = 0, sawFrameRate = 0, sawProfile = 99;
    uint32_t sawMaxBFrames = 99;
    uint32_t sawSignalColorInfo = 0, signalColorInfoCount = 0;
    uint32_t sawStrideScanline = 0;
    uint32_t syncFrameRequests = 0;
    uint32_t width = 0, height = 0;
    uint32_t bitDepth = (8u << 16) | 8u;
    bool emitNoshowNext = false;
    bool largeNextBitstream = false;
    bool nextFrameKey = true;
    uint32_t encodedFrames = 0;
    uint32_t decodedFrames = 0;
    std::vector<uint8_t> lastInputData;
    uint32_t lastInputBytes = 0;
    std::vector<FwBuf> pendingInputs;
    std::vector<FwBuf> freeOutputs;
};

static IOLock gDeviceLock;
static struct qcom_iris_core gCore;
static std::map<uint32_t, MappedBuf> gIovaMap;
static uint32_t gNextIova = 0x20000000u;
static std::map<uint32_t, FwSession> gFwSessions;

/* Configure test expectations for the next opened session */
static uint32_t gNextDecBitDepth = (8u << 16) | 8u;
static bool gNextEmitNoshowOnce = false;
static bool gNextLargeEnc = false;
/* Tiles: the firmware codes every picture alone when the GOP is 0 (as the VPU does), or takes pictures and never answers; the pictures
 * it was given and the fixed QP. */
static bool gFwIntra = false, gFwStall = false;
static unsigned gFwDrains = 0;
static std::vector<std::vector<uint8_t>> gFwPictures;
static uint32_t gFwQp;

static uint8_t *iovaToCpu(uint64_t addr, uint32_t *outSize = nullptr) {
    auto it = gIovaMap.find(uint32_t(addr));
    if (it == gIovaMap.end()) return nullptr;
    if (outSize) *outSize = it->second.bytes;
    return it->second.cpu;
}

static struct qcom_iris_session *findCoreSession(uint32_t sid) {
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i)
        if (gCore.sessions[i] && gCore.sessions[i]->session_id == sid) return gCore.sessions[i];
    return nullptr;
}

static void fwDeliver(struct qcom_iris_session *s, const void *msg, uint32_t size) {
    CHECK(qcom_iris_hfi_valid(msg, size));
    qcom_iris_session_handle(s, msg);
}

static void fwDeliverBufferDone(struct qcom_iris_session *s, uint32_t hfiType, uint32_t port,
                                uint32_t index, uint64_t addr, uint32_t dataSize, uint32_t flags,
                                uint64_t ts, uint32_t pictureType) {
    uint8_t msg[512];
    struct qcom_iris_hfi_writer w;
    qcom_iris_hfi_begin(&w, msg, sizeof msg, s->session_id, 1);
    if (pictureType) qcom_iris_hfi_add(&w, HFI_PROP_PICTURE_TYPE, 0, HFI_PAYLOAD_U32, port, 0, &pictureType, 4);
    struct qcom_iris_hfi_buffer b = {};
    b.type = hfiType; b.index = index; b.base_address = addr;
    b.data_size = dataSize; b.flags = flags; b.timestamp = ts;
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, port, 0, &b, sizeof b);
    fwDeliver(s, msg, qcom_iris_hfi_size(&w));
}

/* Real Annex-B H.264 SPS (High 100, 1920x1080, level 4.0) + PPS + IDR / P slice */
static const uint8_t kH264Sps[] = {0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0xc0, 0x44};
static const uint8_t kH264Pps[] = {0x68, 0xeb, 0xec, 0xb2, 0x2c};
static const uint8_t kH264Idr[] = {0x65, 0x88, 0x84, 0x00, 0x33, 0xff, 0xaa, 0xbb};
static const uint8_t kH264NonIdr[] = {0x41, 0x9a, 0x22, 0x11, 0x55, 0x66};

/* Real Annex-B HEVC VPS + SPS (WITH 00 00 03 emulation prevention bytes in general_constraint_indicator_flags!) + PPS + IDR/Trail.
 * SPS NAL:
 *   [0..1]   = 0x42, 0x01 (NAL type 33, nuh_temporal_id_plus1 = 1)
 *   [2]      = 0x01 (vps_id=0, max_sub_layers_minus1=0, nesting=1)
 *   [3]      = 0x01 (general_profile_space=0, tier=0, profile_idc=1 Main)
 *   [4..7]   = 0x60, 0x00, 0x00, 0x00 (compat flags) -> with EPB: 0x60, 0x00, 0x00, 0x03, 0x00!
 *   [8..13]  = 0x80, 0x00, 0x00, 0x00, 0x00, 0x00 (constraint flags) -> with EPB: 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00!
 *   [14]     = 0x78 (general_level_idc = 120 = Level 4.0!)
 */
static const uint8_t kHevcVps[] = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x78, 0xac, 0x09};
static const uint8_t kHevcSpsEpb[] = {
    0x42, 0x01, 0x01,
    0x01,                                                 /* profile_space/tier/idc = 1 */
    0x60, 0x00, 0x00, 0x03, 0x00,                         /* compat flags (EPB!) */
    0x80, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,       /* constraint flags (2 EPBs!) */
    0x78,                                                 /* general_level_idc = 0x78 (120 = L4.0) */
    0xa0, 0x02, 0x80, 0x80, 0x2d, 0x16, 0x59, 0x59, 0xa4
};
static const uint8_t kHevcPps[] = {0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40};
static const uint8_t kHevcIdr[] = {0x26, 0x01, 0xaf, 0x08, 0x42, 0x10, 0xde, 0xad}; /* NAL type 19 = IDR_W_RADL */
static const uint8_t kHevcTrail[] = {0x02, 0x01, 0xd0, 0x11, 0x22, 0x33};          /* NAL type 1 = TRAIL_R */

static void appendStart(std::vector<uint8_t> &v, const uint8_t *nal, size_t n) {
    v.push_back(0); v.push_back(0); v.push_back(0); v.push_back(1);
    v.insert(v.end(), nal, nal + n);
}

static void fwProcessPending(struct qcom_iris_session *s, FwSession &fw) {
    if (!fw.encoder) {
        if (!fw.sentSettingsChange && !fw.pendingInputs.empty()) {
            fw.sentSettingsChange = true;
            uint8_t msg[512];
            struct qcom_iris_hfi_writer w;
            qcom_iris_hfi_begin(&w, msg, sizeof msg, s->session_id, 1);
            const uint32_t res = (fw.width << 16) | fw.height;
            const uint32_t crop[2] = {0, 0};
            const uint32_t frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG;
            const uint32_t minOut = 4;
            const uint32_t fg = 1, sb = 1;
            qcom_iris_hfi_add(&w, HFI_PROP_BITSTREAM_RESOLUTION, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &res, 4);
            qcom_iris_hfi_add(&w, HFI_PROP_CROP_OFFSETS, 0, HFI_PAYLOAD_64_PACKED, HFI_PORT_BITSTREAM, 0, crop, 8);
            qcom_iris_hfi_add(&w, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &fw.bitDepth, 4);
            qcom_iris_hfi_add(&w, HFI_PROP_CODED_FRAMES, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &frames, 4);
            qcom_iris_hfi_add(&w, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &minOut, 4);
            if (fw.codec == HFI_CODEC_DECODE_AV1) {
                qcom_iris_hfi_add(&w, HFI_PROP_AV1_FILM_GRAIN_PRESENT, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &fg, 4);
                qcom_iris_hfi_add(&w, HFI_PROP_AV1_SUPER_BLOCK_ENABLED, 0, HFI_PAYLOAD_U32, HFI_PORT_BITSTREAM, 0, &sb, 4);
            }
            qcom_iris_hfi_add(&w, HFI_CMD_SETTINGS_CHANGE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_BITSTREAM, 0, NULL, 0);
            fwDeliver(s, msg, qcom_iris_hfi_size(&w));
            return;
        }
        while (fw.outputStarted && !fw.pendingInputs.empty() && !fw.freeOutputs.empty()) {
            if (fw.emitNoshowNext) {
                fw.emitNoshowNext = false;
                FwBuf ob = fw.freeOutputs.front();
                fw.freeOutputs.erase(fw.freeOutputs.begin());
                /* Return hidden alt-ref frame with HFI_GEN2_PICTURE_NOSHOW (non-zero size, must be recycled without error!). */
                fwDeliverBufferDone(s, HFI_BUFFER_RAW, HFI_PORT_RAW, ob.index, ob.addr, ob.size, 0,
                                    fw.pendingInputs.front().timestamp, HFI_GEN2_PICTURE_NOSHOW | HFI_GEN2_PICTURE_I);
                continue;
            }
            FwBuf ib = fw.pendingInputs.front();
            fw.pendingInputs.erase(fw.pendingInputs.begin());
            FwBuf ob = fw.freeOutputs.front();
            fw.freeOutputs.erase(fw.freeOutputs.begin());
            uint8_t *dst = iovaToCpu(ob.addr);
            if (dst && ob.size >= 64) {
                if ((fw.bitDepth & 0xffff) == 10) {
                    /* P010: top 10 bits carry pattern 0x5A00 */
                    uint16_t *w16 = reinterpret_cast<uint16_t *>(dst);
                    for (uint32_t k = 0; k < 32; ++k) w16[k] = 0x5A00u;
                } else {
                    memset(dst, 0x5A, 64);
                }
            }
            fw.decodedFrames++;
            fwDeliverBufferDone(s, HFI_BUFFER_BITSTREAM, HFI_PORT_BITSTREAM, ib.index, ib.addr, 0, 0, ib.timestamp, 0);
            fwDeliverBufferDone(s, HFI_BUFFER_RAW, HFI_PORT_RAW, ob.index, ob.addr, ob.size, 0, ib.timestamp, HFI_GEN2_PICTURE_IDR);
        }
    } else {
        while (!gFwStall && fw.inputStarted && fw.outputStarted && !fw.pendingInputs.empty() && !fw.freeOutputs.empty()) {
            FwBuf ib = fw.pendingInputs.front();
            fw.pendingInputs.erase(fw.pendingInputs.begin());
            FwBuf ob = fw.freeOutputs.front();
            fw.freeOutputs.erase(fw.freeOutputs.begin());
            const bool isHevc = fw.codec == HFI_CODEC_ENCODE_HEVC;
            const bool key = fw.encodedFrames == 0 || fw.nextFrameKey || (gFwIntra && fw.sawGop == 0);
            fw.nextFrameKey = false;
            std::vector<uint8_t> bs;
            if (fw.encodedFrames == 0) {
                if (isHevc) {
                    appendStart(bs, kHevcVps, sizeof kHevcVps);
                    appendStart(bs, kHevcSpsEpb, sizeof kHevcSpsEpb);
                    appendStart(bs, kHevcPps, sizeof kHevcPps);
                } else {
                    appendStart(bs, kH264Sps, sizeof kH264Sps);
                    appendStart(bs, kH264Pps, sizeof kH264Pps);
                }
            }
            if (isHevc) {
                appendStart(bs, key ? kHevcIdr : kHevcTrail, key ? sizeof kHevcIdr : sizeof kHevcTrail);
            } else {
                std::vector<uint8_t> slice(key ? kH264Idr : kH264NonIdr,
                                           (key ? kH264Idr : kH264NonIdr) + (key ? sizeof kH264Idr : sizeof kH264NonIdr));
                if (fw.largeNextBitstream) {
                    fw.largeNextBitstream = false;
                    slice.resize(24000, 0x42);
                }
                appendStart(bs, slice.data(), slice.size());
            }
            uint8_t *dst = iovaToCpu(ob.addr);
            CHECK(dst && bs.size() <= ob.size);
            memcpy(dst, bs.data(), bs.size());
            fw.encodedFrames++;
            fwDeliverBufferDone(s, HFI_BUFFER_RAW, HFI_PORT_RAW, ib.index, ib.addr, 0, 0, ib.timestamp, 0);
            fwDeliverBufferDone(s, HFI_BUFFER_BITSTREAM, HFI_PORT_BITSTREAM, ob.index, ob.addr, uint32_t(bs.size()), 0,
                                ib.timestamp, key ? HFI_GEN2_PICTURE_IDR : HFI_GEN2_PICTURE_P);
        }
    }
}

bool QcomIrisDeviceReady(void) { return true; }
IOLock *QcomIrisDeviceLock(void) { return &gDeviceLock; }
struct qcom_iris_core *QcomIrisDeviceCore(void) { return &gCore; }

int QcomIrisDeviceMap(IOMemoryDescriptor *memory, uint64_t offset, uint64_t length, QcomIrisBuffer *b) {
    memset(b, 0, sizeof *b);
    b->memory = memory;
    b->offset = offset;
    b->bytes = length;
    b->iova = gNextIova;
    gNextIova += uint32_t(((length + 0x10000u) & ~0xfffu));
    gIovaMap[b->iova] = {b->iova, memory->backing + offset, uint32_t(length), memory};
    return 0;
}
void QcomIrisDeviceRelease(QcomIrisBuffer *b) {
    gIovaMap.erase(b->iova);
    memset(b, 0, sizeof *b);
}
int QcomIrisDeviceAllocateInternal(uint32_t bytes, uint64_t *device_addr, void **handle) {
    uint32_t *h = static_cast<uint32_t *>(malloc(sizeof(uint32_t)));
    *h = gNextIova;
    *device_addr = gNextIova;
    gNextIova += (bytes + 0x10000u) & ~0xfffu;
    *handle = h;
    return 0;
}
void QcomIrisDeviceReleaseInternal(void *handle) { free(handle); }
static std::mutex gFwCmdMu;
static std::condition_variable gFwCmdCv;
static std::vector<std::vector<uint8_t>> gFwCmdQueue;
static bool gFwThreadStarted = false;
static bool gFwThreadStop = false;
static pthread_t gFwThread;

static void fwHandleCmd(const void *message, uint32_t size);

static bool gFwBusy = false;   /* a command taken from the queue, and not worked on yet */
static void *fwThreadMain(void *) {
    for (;;) {
        std::vector<uint8_t> cmd;
        {
            std::unique_lock<std::mutex> lk(gFwCmdMu);
            gFwCmdCv.wait(lk, [&] { return gFwThreadStop || !gFwCmdQueue.empty(); });
            if (gFwThreadStop && gFwCmdQueue.empty()) break;
            cmd = std::move(gFwCmdQueue.front());
            gFwCmdQueue.erase(gFwCmdQueue.begin());
            gFwBusy = true;
        }
        IOLockLock(&gDeviceLock);
        fwHandleCmd(cmd.data(), uint32_t(cmd.size()));
        IOLockUnlock(&gDeviceLock);
        std::lock_guard<std::mutex> lk(gFwCmdMu);
        gFwBusy = false;
    }
    return nullptr;
}

static void startFwThread() {
    if (!gFwThreadStarted) {
        gFwThreadStarted = true;
        CHECK(pthread_create(&gFwThread, nullptr, fwThreadMain, nullptr) == 0);
    }
}

static void stopFwThread() {
    if (gFwThreadStarted) {
        {
            std::lock_guard<std::mutex> lk(gFwCmdMu);
            gFwThreadStop = true;
        }
        gFwCmdCv.notify_all();
        pthread_join(gFwThread, nullptr);
        gFwThreadStarted = false;
    }
}

bool QcomIrisDeviceWait(struct qcom_iris_session *s, unsigned ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!s->responded) {
        if (IOLockSleepDeadline(&gDeviceLock, s, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    return s->responded;
}
void QcomIrisDeviceSignal(struct qcom_iris_session *s) {
    IOLockWakeup(&gDeviceLock, s, false);
}

int QcomIrisDeviceSend(const void *message, uint32_t size) {
    CHECK(qcom_iris_hfi_valid(message, size));
    startFwThread();
    {
        std::lock_guard<std::mutex> lk(gFwCmdMu);
        const uint8_t *p = static_cast<const uint8_t *>(message);
        gFwCmdQueue.emplace_back(p, p + size);
    }
    gFwCmdCv.notify_all();
    return 0;
}

static void fwHandleCmd(const void *message, uint32_t size) {
    (void)size;
    const auto *hdr = static_cast<const struct qcom_iris_hfi_header *>(message);
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(message, NULL); p; p = qcom_iris_hfi_next(message, p)) {
        if (p->type == HFI_CMD_OPEN) {
            const uint32_t sid = p->payload[0];
            FwSession fw;
            fw.id = sid;
            fw.bitDepth = gNextDecBitDepth;
            fw.emitNoshowNext = gNextEmitNoshowOnce;
            fw.largeNextBitstream = gNextLargeEnc;
            gFwSessions[sid] = fw;
            continue;
        }
        auto it = gFwSessions.find(hdr->session_id);
        if (it == gFwSessions.end()) continue;
        FwSession &fw = it->second;
        struct qcom_iris_session *s = findCoreSession(hdr->session_id);
        if (!s) continue;
        switch (p->type) {
        case HFI_PROP_CODEC:
            fw.codec = p->payload[0];
            fw.encoder = (fw.codec == HFI_CODEC_ENCODE_AVC || fw.codec == HFI_CODEC_ENCODE_HEVC);
            break;
        case HFI_PROP_BITSTREAM_RESOLUTION:
            fw.width = p->payload[0] >> 16;
            fw.height = p->payload[0] & 0xffff;
            break;
        case HFI_PROP_LINEAR_STRIDE_SCANLINE:
            fw.sawStrideScanline = p->payload[0];
            break;
        case 0x0300015b: /* HFI_PROP_DECODE_ORDER_OUTPUT */
            fw.decodeOrder = p->payload[0] != 0;
            break;
        case HFI_PROP_UBWC_STRIDE_SCANLINE:
            fw.sawUbwcProp = true;
            break;
        case HFI_PROP_AV1_FILM_GRAIN_PRESENT:
            if (p->port == HFI_PORT_RAW) fw.sawFilmGrainOpsc = p->payload[0] != 0;
            break;
        case HFI_PROP_AV1_SUPER_BLOCK_ENABLED:
            if (p->port == HFI_PORT_RAW) fw.sawSuperBlockOpsc = p->payload[0] != 0;
            break;
        case HFI_PROP_TIER:
            fw.sawTierVal = p->payload[0];
            break;
        case HFI_PROP_TOTAL_BITRATE:
            fw.sawBitrate = p->payload[0];
            break;
        case HFI_PROP_MAX_GOP_FRAMES:
            fw.sawGop = p->payload[0];
            break;
        case HFI_PROP_QP_PACKED:
            gFwQp = p->payload[0];
            break;
        case HFI_PROP_FRAME_RATE:
            fw.sawFrameRate = p->payload[0];
            break;
        case HFI_PROP_PROFILE:
            fw.sawProfile = p->payload[0];
            break;
        case HFI_PROP_MAX_B_FRAMES:
            fw.sawMaxBFrames = p->payload[0];
            break;
        case HFI_PROP_SIGNAL_COLOR_INFO:
            if (fw.encoder) {
                CHECK(p->port == HFI_PORT_RAW);
                CHECK(p->payload_info == HFI_PAYLOAD_32_PACKED);
                CHECK(!fw.inputStarted);
            }
            fw.sawSignalColorInfo = p->payload[0];
            fw.signalColorInfoCount++;
            break;
        case HFI_PROP_REQUEST_SYNC_FRAME:
            fw.syncFrameRequests++;
            fw.nextFrameKey = true;
            break;
        case HFI_CMD_START:
            if ((!fw.encoder && p->port == HFI_PORT_BITSTREAM) || (fw.encoder && p->port == HFI_PORT_RAW))
                fw.inputStarted = true;
            else
                fw.outputStarted = true;
            fwProcessPending(s, fw);
            break;
        case HFI_CMD_RESUME:
            fwProcessPending(s, fw);
            break;
        case HFI_CMD_STOP: {
            if ((!fw.encoder && p->port == HFI_PORT_BITSTREAM) || (fw.encoder && p->port == HFI_PORT_RAW))
                fw.inputStarted = false;
            else if ((!fw.encoder && p->port == HFI_PORT_RAW) || (fw.encoder && p->port == HFI_PORT_BITSTREAM))
                fw.outputStarted = false;
            uint8_t msg[128];
            struct qcom_iris_hfi_writer w;
            qcom_iris_hfi_begin(&w, msg, sizeof msg, s->session_id, 1);
            qcom_iris_hfi_add(&w, HFI_CMD_STOP, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, p->port, 0, NULL, 0);
            fwDeliver(s, msg, qcom_iris_hfi_size(&w));
            break;
        }
        case HFI_CMD_CLOSE: {
            uint8_t msg[128];
            struct qcom_iris_hfi_writer w;
            qcom_iris_hfi_begin(&w, msg, sizeof msg, s->session_id, 1);
            qcom_iris_hfi_add(&w, HFI_CMD_CLOSE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_NONE, 0, NULL, 0);
            fwDeliver(s, msg, qcom_iris_hfi_size(&w));
            gFwSessions.erase(it);
            break;
        }
        case HFI_CMD_DRAIN: {
            ++gFwDrains;
            uint8_t msg[256];
            struct qcom_iris_hfi_writer w;
            qcom_iris_hfi_begin(&w, msg, sizeof msg, s->session_id, 1);
            qcom_iris_hfi_add(&w, HFI_CMD_DRAIN, fw.encoder ? 0u : uint32_t(HFI_FW_FLAGS_SUCCESS), HFI_PAYLOAD_NONE, p->port, 0, NULL, 0);
            fwDeliver(s, msg, qcom_iris_hfi_size(&w));
            fwProcessPending(s, fw);
            if (!gFwStall && !fw.freeOutputs.empty()) {
                FwBuf ob = fw.freeOutputs.front();
                fw.freeOutputs.erase(fw.freeOutputs.begin());
                const uint32_t outPort = fw.encoder ? HFI_PORT_BITSTREAM : HFI_PORT_RAW;
                const uint32_t outType = fw.encoder ? HFI_BUFFER_BITSTREAM : HFI_BUFFER_RAW;
                fwDeliverBufferDone(s, outType, outPort, ob.index, ob.addr, 0, HFI_BUF_FW_FLAG_LAST, 0, 0);
            }
            break;
        }
        case HFI_CMD_BUFFER: {
            struct qcom_iris_hfi_buffer b;
            memcpy(&b, p->payload, sizeof b);
            if (b.type == HFI_BUFFER_PARTIAL_DATA) fw.sawPartialBuf = true;
            if (b.type == HFI_BUFFER_NON_COMV) fw.sawNonComvBuf = true;
            if (b.flags & HFI_BUF_HOST_FLAG_RELEASE) {
                fwDeliverBufferDone(s, b.type, p->port, b.index, b.base_address, 0, HFI_BUF_FW_FLAG_RELEASE_DONE, 0, 0);
                break;
            }
            const bool isClientIn = fw.encoder ? (b.type == HFI_BUFFER_RAW) : (b.type == HFI_BUFFER_BITSTREAM);
            const bool isClientOut = fw.encoder ? (b.type == HFI_BUFFER_BITSTREAM) : (b.type == HFI_BUFFER_RAW);
            if (isClientIn) {
                if (uint8_t *src = iovaToCpu(b.base_address)) {
                    fw.lastInputBytes = b.data_size;
                    fw.lastInputData.assign(src, src + b.data_size);
                    if (gFwIntra) gFwPictures.push_back(fw.lastInputData);
                }
                fw.pendingInputs.push_back({b.index, b.base_address, b.buffer_size, b.data_size, b.timestamp});
                fwProcessPending(s, fw);
            } else if (isClientOut) {
                fw.freeOutputs.push_back({b.index, b.base_address, b.buffer_size, 0, 0});
                fwProcessPending(s, fw);
            }
            break;
        }
        default: break;
        }
    }
}

/* Core stubs (real session table on gCore) */
extern "C" {
int qcom_iris_core_get(struct qcom_iris_core *) { return 0; }
void qcom_iris_core_put(struct qcom_iris_core *) {}
int qcom_iris_core_init(struct qcom_iris_core *c) { c->state = QcomIrisCoreInit; c->num_vpp_pipe = 4; return 0; }
uint32_t qcom_iris_core_session_id(struct qcom_iris_core *c) { return ++c->next_session_id; }
int qcom_iris_core_add_session(struct qcom_iris_core *c, struct qcom_iris_session *s) {
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i)
        if (!c->sessions[i]) { c->sessions[i] = s; return 0; }
    return -16;
}
void qcom_iris_core_remove_session(struct qcom_iris_core *c, struct qcom_iris_session *s) {
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i)
        if (c->sessions[i] == s) c->sessions[i] = nullptr;
}
}

/* ---- Simulated guest VideoToolbox transport ---- */
struct GuestMsg {
    Header h;
    std::vector<uint8_t> raw;
};

struct GuestHarness {
    void *host = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    std::vector<GuestMsg> received;
    uint64_t nextReq = 1;
    uint32_t nextPoolSurfaceId = 100;
    uint32_t poolFormat = 875704438; /* '420v' */
    uint32_t poolWidth = 1920, poolHeight = 1080;
    uint32_t dbufCount = 0, demtCount = 0, demtDropCount = 0, efdsCount = 0, eemtCount = 0, epbaCount = 0;
    std::vector<uint8_t> lastEpbaRaw;
    std::vector<uint8_t> lastEfdsRecord;
    std::vector<uint8_t> assembledEemtSbuf;
    std::vector<uint8_t> lastEemtSbuf;
    int32_t lastEemtErr = 0;
    uint32_t eemtChunks = 0;
    uint32_t full = 0;       /* so many pieces of coded frames find the queue full */
    int64_t lastTile = -1;
    std::vector<std::pair<int64_t, int32_t>> tiles;   /* TEem: tile, error */

    void resetStats() {
        std::lock_guard<std::mutex> lk(mu);
        received.clear();
        dbufCount = demtCount = demtDropCount = efdsCount = eemtCount = epbaCount = eemtChunks = 0;
        lastEpbaRaw.clear();
        lastEfdsRecord.clear();
        assembledEemtSbuf.clear();
        lastEemtSbuf.clear();
        lastEemtErr = 0;
    }

    static bool onHostSend(void *ctx, const uint8_t *bytes, uint32_t size) {
        auto *self = static_cast<GuestHarness *>(ctx);
        Header h;
        CHECK(header(bytes, size, h));
        if (h.type == cc("Eemt")) {
            std::lock_guard<std::mutex> lk(self->mu);
            if (self->full) { --self->full; return false; }
        }
        GuestMsg gm;
        gm.h = h;
        gm.raw.assign(bytes, bytes + size);

        bool needReply = false;
        std::vector<uint8_t> replyBuf;
        uint32_t replySurface = 0;

        {
            std::lock_guard<std::mutex> lk(self->mu);
            if (h.type == cc("Epba")) {
                self->epbaCount++;
                self->lastEpbaRaw.assign(bytes, bytes + size);
            }
            if (h.type == cc("Dbuf") && (h.flags & FlagHostRequest)) {
                self->dbufCount++;
                uint32_t sid = self->nextPoolSurfaceId++;
                createSurface(sid, self->poolFormat, self->poolWidth, self->poolHeight, false);
                replySurface = sid;
                replyBuf.resize(160);
                Writer w(replyBuf.data(), uint32_t(replyBuf.size()));
                w.header(cc("Dbuf"), FlagGuestReply, h.uuid, h.request);
                w.s32(cc(",err"), 0);
                uint8_t pbUuid[16] = {};
                put32(pbUuid, sid);
                w.uuid(cc(",uui"), pbUuid);
                replyBuf.resize(w.size());
                needReply = true;
            } else if (h.type == cc("Demt")) {
                int32_t err = 0;
                int32_t inf = 0;
                paramS32(bytes, size, cc(",err"), err);
                paramS32(bytes, size, cc(",inf"), inf);
                if (inf & 2) self->demtDropCount++;
                else self->demtCount++;
                if (h.flags & FlagHostRequest) {
                    replyBuf.resize(96);
                    Writer w(replyBuf.data(), uint32_t(replyBuf.size()));
                    w.header(cc("Demt"), FlagGuestReply, h.uuid, h.request);
                    w.s32(cc(",err"), 0);
                    replyBuf.resize(w.size());
                    needReply = true;
                }
            } else if ((h.type == cc("Efds") || h.type == cc("TEcd")) && (h.flags & FlagHostRequest)) {
                self->efdsCount++;
                Param ext;
                if (param(bytes, size, cc(",ext"), ext))
                    self->lastEfdsRecord.assign(ext.value, ext.value + ext.size);
                replyBuf.resize(96);
                Writer w(replyBuf.data(), uint32_t(replyBuf.size()));
                w.header(h.type, FlagGuestReply, h.uuid, h.request);
                w.s32(cc(",err"), 0);
                replyBuf.resize(w.size());
                needReply = true;
            } else if (h.type == cc("Eemt") || h.type == cc("TEem")) {
                int64_t til = -1;
                Param any;
                if (h.type == cc("TEem")) CHECK(param(bytes, size, cc(",sbf"), any));   /* one without is dropped, unanswered */
                if (paramS64(bytes, size, cc(",til"), til)) self->lastTile = til;
                self->eemtChunks++;
                Param sbf;
                if (param(bytes, size, cc(",sbf"), sbf))
                    self->assembledEemtSbuf.insert(self->assembledEemtSbuf.end(), sbf.value, sbf.value + sbf.size);
                if (h.flags & FlagHostRequest) {
                    self->eemtCount++;
                    int32_t err = 0;
                    paramS32(bytes, size, cc(",err"), err);
                    self->lastEemtErr = err;
                    if (h.type == cc("TEem")) { CHECK(self->lastTile >= 0); self->tiles.push_back({self->lastTile, self->lastEemtErr}); self->lastTile = -1; }
                    self->lastEemtSbuf = self->assembledEemtSbuf;
                    self->assembledEemtSbuf.clear();
                    replyBuf.resize(96);
                    Writer w(replyBuf.data(), uint32_t(replyBuf.size()));
                    w.header(h.type, FlagGuestReply, h.uuid, h.request);
                    w.s32(cc(",err"), 0);
                    replyBuf.resize(w.size());
                    needReply = true;
                }
            }
            self->received.push_back(std::move(gm));
        }
        self->cv.notify_all();
        if (needReply) {
            /* Deliver guest reply from a helper call (vt_host_message handles FlagGuestReply without c->lock). */
            vt_host_message(self->host, replyBuf.data(), uint32_t(replyBuf.size()),
                            replySurface ? &replySurface : nullptr, replySurface ? 1u : 0u);
        }
        return true;
    }

    GuestMsg waitReply(uint32_t type, uint64_t req) {
        std::unique_lock<std::mutex> lk(mu);
        const bool ok = cv.wait_for(lk, std::chrono::seconds(5), [&] {
            for (const auto &m : received)
                if (m.h.type == type && (m.h.flags & FlagReply) && m.h.request == req) return true;
            return false;
        });
        CHECK(ok);
        for (const auto &m : received)
            if (m.h.type == type && (m.h.flags & FlagReply) && m.h.request == req) return m;
        abort();
    }

    void waitCondition(std::function<bool()> pred) {
        std::unique_lock<std::mutex> lk(mu);
        const bool ok = cv.wait_for(lk, std::chrono::seconds(5), pred);
        CHECK(ok);
    }

    uint64_t sendSimple(uint32_t type, const uint8_t *uuid) {
        uint8_t buf[128];
        const uint64_t req = nextReq++;
        Writer w(buf, sizeof buf);
        w.header(type, FlagRequest, uuid, req);
        CHECK(vt_host_message(host, buf, w.size(), nullptr, 0) == 0);
        return req;
    }
};

/* The error of a request's answer. */
static int32_t errorOf(const GuestMsg &m) {
    int32_t e = 12345;
    CHECK(paramS32(m.raw.data(), uint32_t(m.raw.size()), cc(",err"), e));
    return e;
}

/* Helper: build a minimal ImageDescription (=fds) with one extension atom */
static std::vector<uint8_t> makeImageDesc(uint32_t codec, uint16_t w, uint16_t h, uint32_t extType, const uint8_t *ext, uint32_t extLen) {
    const uint32_t total = 86 + 8 + extLen;
    std::vector<uint8_t> d(total, 0);
    put32(d.data(), total);
    put32(d.data() + 4, codec);
    d[32] = uint8_t(w >> 8); d[33] = uint8_t(w);
    d[34] = uint8_t(h >> 8); d[35] = uint8_t(h);
    put32(d.data() + 86, 8 + extLen);
    put32(d.data() + 90, extType);
    if (extLen) memcpy(d.data() + 94, ext, extLen);
    return d;
}

static std::vector<uint8_t> makeSampleBuf(const uint8_t *sdat, uint32_t sdatLen) {
    const uint32_t total = 8 + 8 + sdatLen;
    std::vector<uint8_t> out(total, 0);
    put32(out.data(), total);
    put32(out.data() + 4, cc("sbuf"));
    put32(out.data() + 8, 8 + sdatLen);
    put32(out.data() + 12, cc("sdat"));
    memcpy(out.data() + 16, sdat, sdatLen);
    return out;
}

static void appendRawPara(std::vector<uint8_t> &msg, uint32_t key, uint32_t type, const uint8_t *val, uint32_t len) {
    const size_t at = msg.size();
    msg.resize(at + 16 + len);
    put32(msg.data() + at, 16 + len);
    put32(msg.data() + at + 4, cc("para"));
    put32(msg.data() + at + 8, key);
    put32(msg.data() + at + 12, type);
    if (len) memcpy(msg.data() + at + 16, val, len);
}

static bool containsBytes(const std::vector<uint8_t> &hay, const uint8_t *needle, size_t n) {
    if (!n || hay.size() < n) return false;
    for (size_t i = 0; i + n <= hay.size(); ++i)
        if (!memcmp(hay.data() + i, needle, n)) return true;
    return false;
}

/* ---- Direct iris-encoder device test (through real IrisMedia + IrisSession + IrisBuffers) ---- */
static void testDirectIrisEncoder() {
    CHECK(iris_media_devices() == 2);
    CHECK(iris_media_is_up(IrisMediaDecoder));
    CHECK(iris_media_is_up(IrisMediaEncoder));
    CHECK(!strcmp(iris_media_card(IrisMediaDecoder), "iris decoder"));
    CHECK(strstr(iris_media_card(IrisMediaEncoder), "encoder") != nullptr);

    struct EncSink {
        std::mutex mu;
        std::condition_variable cv;
        unsigned dqOut = 0, dqCap = 0, eos = 0;
        uint32_t lastCapFlags = 0, lastCapBytes = 0;
    } es;
    iris_media_set_sink(IrisMediaEncoder, [](void *ctx, const uint8_t *ev, uint32_t sz) {
        auto *s = static_cast<EncSink *>(ctx);
        uint32_t kind = 0; memcpy(&kind, ev, 4);
        std::lock_guard<std::mutex> lk(s->mu);
        if (kind == 1 && sz >= 8 + 152) {
            uint32_t type = 0, flags = 0, bytes = 0;
            memcpy(&type, ev + 8 + 4, 4);
            memcpy(&flags, ev + 8 + 12, 4);
            memcpy(&bytes, ev + 8 + 88, 4);
            if (type == 10) s->dqOut++;
            else if (type == 9) { s->dqCap++; s->lastCapFlags = flags; s->lastCapBytes = bytes; }
        } else if (kind == 2 && sz >= 12) {
            uint32_t evType = 0; memcpy(&evType, ev + 8, 4);
            if (evType == 2) s->eos++;
        }
        s->cv.notify_all();
    }, &es);

    uint32_t sid = 0;
    CHECK(iris_media_open(IrisMediaEncoder, &sid) == 0 && sid);
    /* Enum framesizes for H264, HEVC, NV12; reject AV1 on encoder */
    uint32_t sz[11] = {0, 0x34363248};
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 74, sz, sizeof sz, sizeof sz) == 0 && sz[3] == 96 && sz[4] == 8192);
    sz[1] = 0x43564548;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 74, sz, sizeof sz, sizeof sz) == 0);
    sz[1] = 0x31305641;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 74, sz, sizeof sz, sizeof sz) != 0);

    /* Portrait 1080x1920 H.264 encode: stride must align 1080 -> 1152 (128B), scanline 1920 (32B) */
    struct {
        uint32_t type, pad, width, height, pixelformat, field, colorspace;
        struct { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; } planes[8];
        uint8_t num_planes, flags, ycbcr, quantization, xfer, reserved[7], rest[8];
    } f = {};
    f.type = 9; f.width = 1080; f.height = 1920; f.pixelformat = 0x34363248; f.num_planes = 1;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 5, &f, sizeof f, sizeof f) == 0);
    const uint32_t capSize = f.planes[0].sizeimage;
    CHECK(capSize > 0 && (capSize & 4095) == 0);

    memset(&f, 0, sizeof f);
    f.type = 10; f.width = 1080; f.height = 1920; f.pixelformat = 0x3231564e; f.num_planes = 1;
    f.quantization = 1; /* V4L2_QUANTIZATION_FULL_RANGE */
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 5, &f, sizeof f, sizeof f) == 0);
    CHECK(f.width == 1152 && f.height == 1920 && f.planes[0].bytesperline == 1152 && f.quantization == 1);
    const uint32_t inSize = f.planes[0].sizeimage;
    CHECK(inSize == (((1152u * 1920u * 3u / 2u) + 4095u) & ~4095u));
    /* G_FMT echoes quantization on both OUTPUT and CAPTURE */
    {
        auto gf = f;
        memset(&gf, 0, sizeof gf); gf.type = 10;
        CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 4, &gf, sizeof gf, sizeof gf) == 0 && gf.quantization == 1);
        memset(&gf, 0, sizeof gf); gf.type = 9;
        CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 4, &gf, sizeof gf, sizeof gf) == 0 && gf.quantization == 1);
    }

    /* Controls: bitrate, GOP, QP, profile, level, prepend SPS/PPS, frame rate */
    uint32_t ctrl[2] = {0x009909cf, 10000000};
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[1] = 0;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 27, ctrl, sizeof ctrl, sizeof ctrl) == 0 && ctrl[1] == 10000000);
    ctrl[0] = 0x009909cb; ctrl[1] = 45;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990a6b; ctrl[1] = 4; /* H264 High */
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990a67; ctrl[1] = 14; /* H264 Level */
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990a5e; ctrl[1] = 22; /* H264 I-frame QP */
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b84; ctrl[1] = 1; /* Prepend SPS/PPS */
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    /* Reject HEVC control on H.264 session */
    ctrl[0] = 0x00990b67; ctrl[1] = 0;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) != 0);
    /* Frame rate via S_PARM */
    uint32_t parm[51] = {};
    parm[0] = 10; parm[3] = 1; parm[4] = 60;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 22, parm, sizeof parm, sizeof parm) == 0 && parm[4] == 60);

    uint32_t req[5] = {2, 10, 2, 0, 0};
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 8, req, sizeof req, sizeof req) == 0 && req[0] == 2);
    uint32_t reqC[5] = {2, 9, 2, 0, 0};
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 8, reqC, sizeof reqC, sizeof reqC) == 0 && reqC[0] == 2);

    IOBufferMemoryDescriptor *inBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, inSize, 16384);
    IOBufferMemoryDescriptor *capBuf0 = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, capSize, 16384);
    IOBufferMemoryDescriptor *capBuf1 = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, capSize, 16384);
    struct {
        uint32_t index, type, bytesused, flags, field, pad0;
        int64_t sec, usec; uint8_t tc[16]; uint32_t seq, memory; uint64_t m; uint32_t length, r2, rfd, p1;
        struct { uint32_t bytesused, length; uint64_t m; uint32_t data_offset, res[11]; } plane;
    } b = {};
    /* Queue CAPTURE buffers before STREAMON */
    b.type = 9; b.memory = 2; b.length = 1; b.plane.length = capSize;
    b.index = 0; b.plane.m = 0x3000; CHECK(iris_media_qbuf(IrisMediaEncoder, sid, &b, capBuf0) == 0);
    b.index = 1; b.plane.m = 0x3001; CHECK(iris_media_qbuf(IrisMediaEncoder, sid, &b, capBuf1) == 0);

    uint32_t t = 10; CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 18, &t, 4, 0) == 0);
    t = 9; CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 18, &t, 4, 0) == 0);
    {
        /* Verify HFI_PROP_SIGNAL_COLOR_INFO carried full-range = 1 (0x36000003). */
        uint32_t colorInfo = 0;
        for (int tries = 0; tries < 200; ++tries) {
            IOLockLock(&gDeviceLock);
            if (gFwSessions.size() == 1 && gFwSessions.begin()->second.signalColorInfoCount >= 1)
                colorInfo = gFwSessions.begin()->second.sawSignalColorInfo;
            IOLockUnlock(&gDeviceLock);
            if (colorInfo) break;
            IOSleep(5);
        }
        CHECK(colorInfo == 0x36000003u);
    }

    /* Dynamic bitrate + force keyframe while streaming */
    ctrl[0] = 0x009909cf; ctrl[1] = 6000000;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x009909e5; ctrl[1] = 1;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);

    /* Submit 1 NV12 frame -> receive Annex-B bitstream + BufFlagKeyframe (0x8) */
    memset(&b, 0, sizeof b);
    b.type = 10; b.index = 0; b.memory = 2; b.length = 1; b.sec = 77;
    b.plane.length = inSize; b.plane.bytesused = inSize; b.plane.m = 0x4000;
    CHECK(iris_media_qbuf(IrisMediaEncoder, sid, &b, inBuf) == 0);
    {
        std::unique_lock<std::mutex> lk(es.mu);
        CHECK(es.cv.wait_for(lk, std::chrono::seconds(3), [&] { return es.dqOut >= 1 && es.dqCap >= 1; }));
        CHECK((es.lastCapFlags & 0x8u) != 0 && es.lastCapBytes > 0);
    }

    /* Drain with EncCmdStop (1) -> LAST + EOS, then resume with EncCmdStart (0) */
    uint32_t encCmd[10] = {1};
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 77, encCmd, sizeof encCmd, sizeof encCmd) == 0);
    {
        std::unique_lock<std::mutex> lk(es.mu);
        CHECK(es.cv.wait_for(lk, std::chrono::seconds(3), [&] { return es.eos >= 1 && (es.lastCapFlags & 0x00100000u); }));
    }
    encCmd[0] = 0;
    CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 77, encCmd, sizeof encCmd, sizeof encCmd) == 0);

    /* Verify STOP on encoder OUTPUT (HFI_PORT_RAW) pauses INPUT, NOT OUTPUT! */
    t = 10; CHECK(iris_media_ioctl(IrisMediaEncoder, sid, 19, &t, 4, 0) == 0);
    struct qcom_iris_session *curSess = nullptr;
    for (unsigned i = 0; i < QcomIrisMaxSessions; ++i)
        if (gCore.sessions[i] && gCore.sessions[i]->encoder) curSess = gCore.sessions[i];
    CHECK(curSess != nullptr);
    CHECK((curSess->sub_state & QcomIrisSubInputPause) != 0);
    CHECK((curSess->sub_state & QcomIrisSubOutputPause) == 0);

    CHECK(iris_media_close(IrisMediaEncoder, sid) == 0);
    inBuf->release(); capBuf0->release(); capBuf1->release();

    /* HEVC encoder direct controls: CBR/peak bitrate, HEVC profile/level, QP, temporal layers */
    uint32_t hevcSid = 0;
    CHECK(iris_media_open(IrisMediaEncoder, &hevcSid) == 0 && hevcSid);
    memset(&f, 0, sizeof f);
    f.type = 9; f.width = 1280; f.height = 720; f.pixelformat = 0x43564548; f.num_planes = 1;
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 5, &f, sizeof f, sizeof f) == 0);
    ctrl[0] = 0x009909ce; ctrl[1] = 1; /* CBR */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x009909d0; ctrl[1] = 15000000; /* peak bitrate */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b67; ctrl[1] = 0; /* HEVC Main */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b68; ctrl[1] = 7; /* HEVC Level */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b5a; ctrl[1] = 24; /* HEVC I-frame QP */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b58; ctrl[1] = 10; /* HEVC min QP */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b59; ctrl[1] = 44; /* HEVC max QP */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b5e; ctrl[1] = 1; /* HEVC hier coding type */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    ctrl[0] = 0x00990b5f; ctrl[1] = 2; /* HEVC hier coding layers */
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) == 0);
    /* Reject H.264 control on HEVC session */
    ctrl[0] = 0x00990a6b; ctrl[1] = 4;
    CHECK(iris_media_ioctl(IrisMediaEncoder, hevcSid, 28, ctrl, sizeof ctrl, sizeof ctrl) != 0);
    CHECK(iris_media_close(IrisMediaEncoder, hevcSid) == 0);
    CHECK(gIovaMap.empty());
    printf("direct iris-encoder (H.264 portrait 1080x1920 + HEVC controls, keyframe, EncCmdStop/Start, STOP pause): ok\n");
}

/* ---- Full VtHost decode test helper (AV1, VP9, H.264, HEVC; 8-bit & 10-bit) ---- */
static void testVtDecode(GuestHarness &g, uint32_t codec, uint16_t w, uint16_t h, bool tenBit,
                         uint32_t extType, const std::vector<uint8_t> &ext,
                         const std::vector<uint8_t> &frame1, const std::vector<uint8_t> &frame2,
                         bool testNoshow, bool expectDupSeqSuppressed = false) {
    g.resetStats();
    g.poolFormat = tenBit ? cc("x420") : 875704438;
    g.poolWidth = w;
    g.poolHeight = h;
    gNextDecBitDepth = tenBit ? ((10u << 16) | 10u) : ((8u << 16) | 8u);
    gNextEmitNoshowOnce = testNoshow;

    uint8_t uuid[16] = {};
    put32(uuid, codec);
    put32(uuid + 4, tenBit ? 10 : 8);

    /* +dec */
    {
        uint8_t buf[128];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("+dec"), FlagRequest, uuid, req);
        wr.s32(cc(",cod"), int32_t(codec));
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("+dec"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    }
    /* dsup & dcop */
    {
        const uint64_t req = g.sendSimple(cc("dsup"), uuid);
        GuestMsg rep = g.waitReply(cc("dsup"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);

        Plist p;
        const int key = p.string("UsingHardwareAcceleratedVideoDecoder");
        uint8_t buf[256];
        const uint64_t req2 = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("dcop"), FlagRequest, uuid, req2);
        wr.plist(cc(",key"), p, key);
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep2 = g.waitReply(cc("dcop"), req2);
        int32_t err2 = -1; CHECK(paramS32(rep2.raw.data(), uint32_t(rep2.raw.size()), cc(",err"), err2) && err2 == 0);
    }
    /* dsta */
    {
        auto fds = makeImageDesc(codec, w, h, extType, ext.data(), uint32_t(ext.size()));
        std::vector<uint8_t> msg(48, 0);
        const uint64_t req = g.nextReq++;
        put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
        put32(msg.data() + 8, cc("dsta")); put32(msg.data() + 12, FlagRequest);
        memcpy(msg.data() + 16, uuid, 16); put64(msg.data() + 32, req);
        appendRawPara(msg, cc(",fds"), cc("=fds"), fds.data(), uint32_t(fds.size()));
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("dsta"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    }
    /* dfrm frame 1 & frame 2 (async) */
    auto sendDfrm = [&](int64_t fid, const std::vector<uint8_t> &sdat) {
        auto sbuf = makeSampleBuf(sdat.data(), uint32_t(sdat.size()));
        std::vector<uint8_t> msg(48, 0);
        const uint64_t req = g.nextReq++;
        put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
        put32(msg.data() + 8, cc("dfrm")); put32(msg.data() + 12, FlagRequest);
        memcpy(msg.data() + 16, uuid, 16); put64(msg.data() + 32, req);
        uint8_t fb[8]; put64(fb, uint64_t(fid));
        uint8_t fl[4]; put32(fl, 1); /* async */
        appendRawPara(msg, cc(",frm"), cc("=s64"), fb, 8);
        appendRawPara(msg, cc(",dfl"), cc("=s32"), fl, 4);
        appendRawPara(msg, cc(",sbf"), cc("=sbf"), sbuf.data(), uint32_t(sbuf.size()));
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("dfrm"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    };
    sendDfrm(1, frame1);
    g.waitCondition([&] { return g.demtCount >= 1; });
    CHECK(g.demtDropCount == 0);

    /* Inspect firmware session invariants while open */
    {
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.size() == 1);
        const FwSession &fw = gFwSessions.begin()->second;
        CHECK(fw.decodeOrder);
        if (codec == cc("av01")) {
            CHECK(fw.sawPartialBuf && !fw.sawNonComvBuf);
            CHECK(fw.sawUbwcProp && fw.sawFilmGrainOpsc && fw.sawSuperBlockOpsc);
            if (expectDupSeqSuppressed) CHECK(fw.lastInputBytes == frame1.size());
        } else if (codec == cc("hvc1")) {
            CHECK(fw.sawTierVal == 1);
        }
        IOLockUnlock(&gDeviceLock);
    }

    sendDfrm(2, frame2);
    g.waitCondition([&] { return g.demtCount >= 2; });
    CHECK(g.demtDropCount == 0);

    /* Verify decoded pixel data landed in the last pool surface */
    {
        std::lock_guard<std::mutex> lk(gSurfMu);
        const FakeSurface &last = gSurfaces.rbegin()->second;
        if (tenBit) {
            uint16_t px = 0; memcpy(&px, last.mem + last.plane0Off, 2);
            CHECK(px == 0x5A00u);
        } else {
            CHECK(last.mem[last.plane0Off] == 0x5Au);
        }
    }

    /* dfin, dinv, -dec */
    {
        const uint64_t rFin = g.sendSimple(cc("dfin"), uuid);
        GuestMsg repFin = g.waitReply(cc("dfin"), rFin);
        int32_t err = -1; CHECK(paramS32(repFin.raw.data(), uint32_t(repFin.raw.size()), cc(",err"), err) && err == 0);
        const uint64_t rInv = g.sendSimple(cc("dinv"), uuid);
        GuestMsg repInv = g.waitReply(cc("dinv"), rInv);
        CHECK(paramS32(repInv.raw.data(), uint32_t(repInv.raw.size()), cc(",err"), err) && err == 0);
        g.sendSimple(cc("-dec"), uuid);
    }
    destroyAllSurfaces();
}

/* ---- Full VtHost encode test (H.264 and HEVC) ---- */
/* Every command sent to the device has been worked on. */
static void deviceIdle() {
    for (int i = 0; i < 2000; ++i) {
        {
            std::lock_guard<std::mutex> lk(gFwCmdMu);
            if (gFwCmdQueue.empty() && !gFwBusy) return;
        }
        usleep(1000);
    }
    CHECK(!"the device is idle");
}
/* A session closes behind its last answer: the next test starts when the device has none left. */
static void sessionsGone() {
    bool gone = false;
    for (int i = 0; i < 2000 && !gone; ++i) {
        IOLockLock(&gDeviceLock);
        gone = gFwSessions.empty();
        IOLockUnlock(&gDeviceLock);
        if (!gone) usleep(5000);
    }
    CHECK(gone);
}

static void testVtEncode(GuestHarness &g, uint32_t codec, uint32_t w, uint32_t h, uint32_t finishFourcc) {
    sessionsGone();
    g.resetStats();
    gNextLargeEnc = false;

    uint8_t uuid[16] = {};
    put32(uuid, codec);
    put32(uuid + 4, 0xE4C0);

    /* encs: must advertise both avc1 and hvc1 */
    {
        const uint64_t req = g.sendSimple(cc("encs"), uuid);
        GuestMsg rep = g.waitReply(cc("encs"), req);
        Param enc;
        CHECK(param(rep.raw.data(), uint32_t(rep.raw.size()), cc(",enc"), enc));
        std::vector<uint8_t> raw(enc.value, enc.value + enc.size);
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videoencoder.iris.avc"), 32));
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videoencoder.iris.hevc"), 33));
    }

    /* +enc */
    {
        uint8_t buf[128];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("+enc"), FlagRequest, uuid, req);
        wr.s32(cc(",cod"), int32_t(codec));
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("+enc"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    }

    /* esup & ecop */
    {
        const uint64_t req = g.sendSimple(cc("esup"), uuid);
        GuestMsg rep = g.waitReply(cc("esup"), req);
        /* A property missing here is refused by VideoToolbox itself: it would never come. */
        for (const char *name : {"AverageBitRate", "ExpectedFrameRate", "MaxKeyFrameInterval", "ProfileLevel", "RealTime"})
            CHECK(containsBytes(rep.raw, reinterpret_cast<const uint8_t *>(name), strlen(name)));
        CHECK(!containsBytes(rep.raw, reinterpret_cast<const uint8_t *>("Quality"), 7));
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);

        Plist p;
        const int key = p.string("UsingHardwareAcceleratedVideoEncoder");
        uint8_t buf[256];
        const uint64_t req2 = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("ecop"), FlagRequest, uuid, req2);
        wr.plist(cc(",key"), p, key);
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep2 = g.waitReply(cc("ecop"), req2);
        int32_t err2 = -1; CHECK(paramS32(rep2.raw.data(), uint32_t(rep2.raw.size()), cc(",err"), err2) && err2 == 0);

        /* Unknown ecop must return kVTPropertyNotSupportedErr (-12900) */
        Plist pBad;
        const int kBad = pBad.string("MVHEVCVideoLayerIDs");
        const uint64_t req3 = g.nextReq++;
        Writer wr3(buf, sizeof buf);
        wr3.header(cc("ecop"), FlagRequest, uuid, req3);
        wr3.plist(cc(",key"), pBad, kBad);
        CHECK(vt_host_message(g.host, buf, wr3.size(), nullptr, 0) == 0);
        GuestMsg rep3 = g.waitReply(cc("ecop"), req3);
        int32_t err3 = 0; CHECK(paramS32(rep3.raw.data(), uint32_t(rep3.raw.size()), cc(",err"), err3) && err3 == -12900);
    }

    /* eset: bitrate, GOP, FPS, ProfileLevel */
    auto sendEsetInt = [&](const char *k, int64_t v) {
        Plist pk, pv;
        const int nk = pk.string(k), nv = pv.integer(v);
        uint8_t buf[384];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("eset"), FlagRequest, uuid, req);
        wr.plist(cc(",key"), pk, nk);
        wr.plist(cc(",val"), pv, nv);
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("eset"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    };
    auto sendEsetStr = [&](const char *k, const char *v) {
        Plist pk, pv;
        const int nk = pk.string(k), nv = pv.string(v);
        uint8_t buf[384];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("eset"), FlagRequest, uuid, req);
        wr.plist(cc(",key"), pk, nk);
        wr.plist(cc(",val"), pv, nv);
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("eset"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    };
    auto sendEsetBool = [&](const char *k, bool v) {
        Plist pk, pv;
        const int nk = pk.string(k), nv = pv.boolean(v);
        uint8_t buf[384];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("eset"), FlagRequest, uuid, req);
        wr.plist(cc(",key"), pk, nk);
        wr.plist(cc(",val"), pv, nv);
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("eset"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
    };
    const bool isHevc = (codec == cc("hvc1"));
    sendEsetInt("AverageBitRate", 1000000);
    /* Request AllowFrameReordering=true (and integer 1): must still force B-frames=0 to preserve invalid-DTS contract. */
    sendEsetBool("AllowFrameReordering", true);
    sendEsetInt("AllowFrameReordering", 1);
    /* Request HEVC_Main10_AutoLevel on HEVC: must clamp to HEVC_Main (0) while encoder input is 8-bit NV12. */
    sendEsetStr("ProfileLevel", isHevc ? "HEVC_Main10_AutoLevel" : "H264_High_AutoLevel");

    /* esta */
    {
        uint8_t vdi[8]; put32(vdi, w); put32(vdi + 4, h);
        std::vector<uint8_t> msg(48, 0);
        const uint64_t req = g.nextReq++;
        put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
        put32(msg.data() + 8, cc("esta")); put32(msg.data() + 12, FlagRequest);
        memcpy(msg.data() + 16, uuid, 16); put64(msg.data() + 32, req);
        appendRawPara(msg, cc(",vdi"), cc("=dat"), vdi, 8);
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
        GuestMsg rep = g.waitReply(cc("esta"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
        CHECK(g.epbaCount == 1);
        /* Verify Epba advertises BOTH '420v' (875704438) and '420f' (875704422) pixel formats. */
        const uint8_t fmt420v[9] = {0x13, 0, 0, 0, 0, '4', '2', '0', 'v'};
        const uint8_t fmt420f[9] = {0x13, 0, 0, 0, 0, '4', '2', '0', 'f'};
        CHECK(containsBytes(g.lastEpbaRaw, fmt420v, sizeof fmt420v));
        CHECK(containsBytes(g.lastEpbaRaw, fmt420f, sizeof fmt420f));
    }

    /* As VideoToolbox has it: the properties after esta. The device has not started yet, so they hold from the first frame. */
    {
        deviceIdle();
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.size() == 1 && !gFwSessions.begin()->second.outputStarted);
        IOLockUnlock(&gDeviceLock);
        sendEsetInt("AverageBitRate", isHevc ? 12000000 : 8000000);
        Plist all;   /* all at once, and the key frames by time: 1 s of 60 frames comes before 300 */
        const int keys[3] = {all.string("ExpectedFrameRate"), all.string("MaxKeyFrameInterval"), all.string("MaxKeyFrameIntervalDuration")};
        const int values[3] = {all.integer(60), all.integer(isHevc ? 300 : 60), all.integer(isHevc ? 1 : 5)};
        uint8_t buf[512];
        const uint64_t req = g.nextReq++;
        Writer wr(buf, sizeof buf);
        wr.header(cc("emul"), FlagRequest, uuid, req);
        wr.plist(cc(",pro"), all, all.dict(keys, values, 3));
        CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
        CHECK(errorOf(g.waitReply(cc("emul"), req)) == 0);
    }

    /* Create initial NV12 source surface: '420v' for H.264, '420f' (Camera full-range!) for HEVC Frame 1; requirePort=true tests XPC holder path too! */
    const uint32_t firstFmt = isHevc ? cc("420f") : cc("420v");
    FakeSurface *srcSurf = createSurface(500, firstFmt, w, h, !isHevc);
    for (uint32_t y = 0; y < h; ++y)
        memset(srcSurf->mem + srcSurf->plane0Off + y * srcSurf->stride, 0x33, w);
    for (uint32_t y = 0; y < h / 2; ++y)
        memset(srcSurf->mem + srcSurf->plane1Off + y * srcSurf->stride, 0xCC, w);

    auto sendEfrmExpect = [&](int64_t fid, uint32_t surfId, bool forceKey, int32_t expectErr) {
        std::vector<uint8_t> msg(48, 0);
        const uint64_t req = g.nextReq++;
        put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
        put32(msg.data() + 8, cc("efrm")); put32(msg.data() + 12, FlagRequest);
        memcpy(msg.data() + 16, uuid, 16); put64(msg.data() + 32, req);
        uint8_t fb[8]; put64(fb, uint64_t(fid));
        uint8_t pts[24] = {}; put64(pts, uint64_t(fid * 1000)); put32(pts + 8, 60000); put32(pts + 12, 1);
        uint8_t dur[24] = {}; put64(dur, 1000); put32(dur + 8, 60000); put32(dur + 12, 1);
        uint8_t fu[16] = {}; put64(fu, uint64_t(fid));
        appendRawPara(msg, cc(",frm"), cc("=s64"), fb, 8);
        appendRawPara(msg, cc(",pts"), cc("=dat"), pts, 24);
        appendRawPara(msg, cc(",dur"), cc("=dat"), dur, 24);
        appendRawPara(msg, cc(",uui"), cc("=uui"), fu, 16);
        if (forceKey) {
            Plist prp;
            const int k = prp.string("ForceKeyFrame");
            const int v = prp.boolean(true);
            const int d = prp.dict(&k, &v, 1);
            uint8_t pb[256];
            const uint32_t pn = prp.write(d, pb, sizeof pb);
            CHECK(pn > 0);
            appendRawPara(msg, cc(",prp"), cc("=pls"), pb, pn);
        }
        CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), &surfId, 1) == 0);
        GuestMsg rep = g.waitReply(cc("efrm"), req);
        int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == expectErr);
    };
    auto sendEfrm = [&](int64_t fid, uint32_t surfId, bool forceKey) {
        sendEfrmExpect(fid, surfId, forceKey, 0);
    };

    /* Frame 1: IDR */
    uint32_t colorCountBeforeF1 = 0;
    {
        IOLockLock(&gDeviceLock);
        colorCountBeforeF1 = gFwSessions.begin()->second.signalColorInfoCount;
        IOLockUnlock(&gDeviceLock);
    }
    sendEfrm(1, 500, false);
    g.waitCondition([&] { return g.eemtCount >= 1; });
    CHECK(g.lastEemtErr == 0 && g.efdsCount == 1);

    /* Check firmware got aligned stride/scanline + bitrate/GOP/fps/clamped-profile/B-frames=0/default limited color range */
    const uint32_t expectStride = (w + 127u) & ~127u;
    const uint32_t expectScanline = (h + 31u) & ~31u;
    {
        for (int tries = 0; tries < 200; ++tries) {
            bool ready = false;
            IOLockLock(&gDeviceLock);
            if (gFwSessions.size() == 1 && gFwSessions.begin()->second.outputStarted) ready = true;
            IOLockUnlock(&gDeviceLock);
            if (ready) break;
            IOSleep(5);
        }
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.size() == 1);
        const FwSession &fw = gFwSessions.begin()->second;
        CHECK(fw.encoder);
        CHECK(fw.sawStrideScanline == ((expectStride << 16) | expectScanline));
        CHECK(fw.sawBitrate == (isHevc ? 12000000u : 8000000u));
        CHECK(fw.sawGop == 59u);
        CHECK(fw.sawFrameRate == (60u << 16));
        CHECK(fw.sawProfile == (isHevc ? 0u : 4u));
        CHECK(fw.sawMaxBFrames == 0u);
        IOLockUnlock(&gDeviceLock);
    }

    /* Verify firmware received NV12 with exact aligned stride/scanline chroma offset, matching color range, + CAPTURE DMA cache invalidation! */
    uint32_t colorCountAfterF1 = 0;
    {
        IOLockLock(&gDeviceLock);
        const FwSession &fw = gFwSessions.begin()->second;
        const uint32_t yBytes = expectStride * expectScanline;
        CHECK(fw.sawSignalColorInfo == (isHevc ? 0x36000003u : 0x34000003u));
        colorCountAfterF1 = fw.signalColorInfoCount;
        /* said at the start as 420v, and again when the first frame is 420f */
        CHECK(colorCountAfterF1 == colorCountBeforeF1 + (isHevc ? 2 : 1));
        CHECK(fw.lastInputData.size() >= yBytes + expectStride * (expectScanline / 2));
        CHECK(fw.lastInputData[0] == 0x33 && fw.lastInputData[w - 1] == 0x33);
        CHECK(fw.lastInputData[yBytes] == 0xCC && fw.lastInputData[yBytes + w - 1] == 0xCC);
        bool sawCaptureCacheInvalidate = false;
        for (const auto &kv : gIovaMap)
            if (kv.second.desc && kv.second.desc->flushes >= 2) sawCaptureCacheInvalidate = true;
        CHECK(sawCaptureCacheInvalidate);
        IOLockUnlock(&gDeviceLock);
    }

    /* Verify Efds config record: avcC for H.264, hvcC with EPB-stripped general_level_idc=0x78 for HEVC! */
    if (!isHevc) {
        const uint8_t avccHead[5] = {1, 0x64, 0x00, 0x28, 0xff};
        CHECK(containsBytes(g.lastEfdsRecord, avccHead, sizeof avccHead));
        CHECK(containsBytes(g.lastEemtSbuf, kH264Idr, sizeof kH264Idr));
        CHECK(!containsBytes(g.lastEemtSbuf, reinterpret_cast<const uint8_t *>("NotSync"), 7));
    } else {
        /* hvcC header: version=1, general_ptl[0..11] = {0x01, 0x60,0,0,0, 0x80,0,0,0,0,0, 0x78}, ..., chroma=0xfd, luma8=0xf8, chroma8=0xf8! */
        const uint8_t hvccHead[19] = {1, 0x01, 0x60, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x78,
                                      0xf0, 0x00, 0xfc, 0xfd, 0xf8, 0xf8};
        CHECK(containsBytes(g.lastEfdsRecord, hvccHead, sizeof hvccHead));
        CHECK(containsBytes(g.lastEemtSbuf, kHevcIdr, sizeof kHevcIdr));
        CHECK(!containsBytes(g.lastEemtSbuf, reinterpret_cast<const uint8_t *>("NotSync"), 7));
    }
    /* Verify Eemt sample timing info (stia) leaves DTS (bytes 48..71) invalid (all zero) to match B-frames=0. */
    {
        Atom sbuf, stia;
        CHECK(find(g.lastEemtSbuf.data(), uint32_t(g.lastEemtSbuf.size()), cc("sbuf"), sbuf));
        CHECK(find(sbuf.body, sbuf.size, cc("stia"), stia) && stia.size == 72);
        for (uint32_t k = 48; k < 72; ++k) CHECK(stia.body[k] == 0);
    }

    /* Frame 2: P-frame with same pixel format -> Efds NOT re-sent, NotSync present, zero redundant color-range reconfig */
    sendEfrm(2, 500, false);
    g.waitCondition([&] { return g.eemtCount >= 2; });
    CHECK(g.lastEemtErr == 0 && g.efdsCount == 1);
    CHECK(containsBytes(g.lastEemtSbuf, reinterpret_cast<const uint8_t *>("NotSync"), 7));
    {
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.begin()->second.signalColorInfoCount == colorCountAfterF1);
        IOLockUnlock(&gDeviceLock);
    }

    /* Unexpected 10-bit 'x420' surface must be rejected cleanly (-12902), released (refCount==0), and never fed to VPU! */
    {
        createSurface(501, cc("x420"), w, h, false);
        uint32_t encodedBefore = 0;
        IOLockLock(&gDeviceLock);
        encodedBefore = gFwSessions.begin()->second.encodedFrames;
        IOLockUnlock(&gDeviceLock);
        sendEfrmExpect(99, 501, false, -12902);
        {
            std::lock_guard<std::mutex> lk(gSurfMu);
            CHECK(gSurfaces[501].refCount == 0);
        }
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.begin()->second.encodedFrames == encodedBefore);
        IOLockUnlock(&gDeviceLock);
    }

    /* Alternate range ('420f' <-> '420v') must reconfigure HFI_PROP_SIGNAL_COLOR_INFO cleanly! */
    {
        const uint32_t altFmt = isHevc ? cc("420v") : cc("420f");
        const uint32_t altColor = isHevc ? 0x34000003u : 0x36000003u;
        const uint32_t origColor = isHevc ? 0x36000003u : 0x34000003u;
        FakeSurface *altSurf = createSurface(502, altFmt, w, h, false);
        for (uint32_t y = 0; y < h; ++y)
            memset(altSurf->mem + altSurf->plane0Off + y * altSurf->stride, 0x44, w);
        for (uint32_t y = 0; y < h / 2; ++y)
            memset(altSurf->mem + altSurf->plane1Off + y * altSurf->stride, 0xBB, w);
        const uint32_t eemtBefore = g.eemtCount;
        sendEfrm(3, 502, false);
        g.waitCondition([&] { return g.eemtCount >= eemtBefore + 1; });
        CHECK(g.lastEemtErr == 0);
        IOLockLock(&gDeviceLock);
        const FwSession &fw = gFwSessions.begin()->second;
        const uint32_t yBytes = expectStride * expectScanline;
        CHECK(fw.sawSignalColorInfo == altColor);
        CHECK(fw.lastInputData[0] == 0x44 && fw.lastInputData[w - 1] == 0x44);
        CHECK(fw.lastInputData[yBytes] == 0xBB && fw.lastInputData[yBytes + w - 1] == 0xBB);
        IOLockUnlock(&gDeviceLock);

        /* Switching back to original range must restore HFI_PROP_SIGNAL_COLOR_INFO! */
        sendEfrm(4, 500, false);
        g.waitCondition([&] { return g.eemtCount >= eemtBefore + 2; });
        CHECK(g.lastEemtErr == 0);
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.begin()->second.sawSignalColorInfo == origColor);
        IOLockUnlock(&gDeviceLock);
    }

    if (!isHevc) {
        /* Frame 5: ForceKeyFrame -> HFI_PROP_REQUEST_SYNC_FRAME + keyframe Eemt (no NotSync) */
        const uint32_t eemtBase = g.eemtCount;
        sendEfrm(5, 500, true);
        g.waitCondition([&] { return g.eemtCount >= eemtBase + 1; });
        CHECK(!containsBytes(g.lastEemtSbuf, reinterpret_cast<const uint8_t *>("NotSync"), 7));
        {
            IOLockLock(&gDeviceLock);
            CHECK(gFwSessions.begin()->second.syncFrameRequests >= 1);
            gFwSessions.begin()->second.largeNextBitstream = true;
            IOLockUnlock(&gDeviceLock);
        }
        /* Frame 6: Large 24 KiB bitstream -> multi-chunk Eemt (> 16 KiB) */
        const uint32_t chunksBefore = g.eemtChunks;
        { std::lock_guard<std::mutex> lk(g.mu); g.full = 9; }   /* no piece may be lost when the queue is full */
        sendEfrm(6, 500, false);
        g.waitCondition([&] { return g.eemtCount >= eemtBase + 2; });
        CHECK(g.eemtChunks - chunksBefore >= 2 && g.lastEemtSbuf.size() > 24000 && !g.full);

        /* Surface cache LRU eviction test: > 50 unique surface IDs must trigger SurfaceRelease! */
        const uint32_t relBefore = gSurfaceReleases.load();
        for (uint32_t i = 0; i < 52; ++i) {
            const uint32_t sid = 600 + i;
            createSurface(sid, 875704438, w, h, false);
            sendEfrm(10 + i, sid, false);
            g.waitCondition([&] { return g.eemtCount >= eemtBase + 3 + i; });
        }
        CHECK(gSurfaceReleases.load() > relBefore);
    }

    /* The end while a frame is still at the device: it is awaited, not drained (which stops the Milos firmware). */
    {
        const unsigned drains = gFwDrains;
        const uint32_t before = g.eemtCount;
        gFwStall = true;
        sendEfrm(100, 500, false);
        const uint64_t rFin = g.sendSimple(finishFourcc, uuid);
        usleep(300000);
        CHECK(gFwDrains == drains && g.eemtCount == before);
        IOLockLock(QcomIrisDeviceLock());
        gFwStall = false;
        struct qcom_iris_core *core = QcomIrisDeviceCore();
        for (unsigned i = 0; i < QcomIrisMaxSessions; ++i)
            if (core->sessions[i]) fwProcessPending(core->sessions[i], gFwSessions.begin()->second);
        IOLockUnlock(QcomIrisDeviceLock());
        CHECK(errorOf(g.waitReply(finishFourcc, rFin)) == 0 && gFwDrains == drains && g.eemtCount == before + 1 && g.lastEemtErr == 0);
        /* A device that keeps it back is drained in the end, and the frame handed over as dropped. */
        gFwStall = true;
        sendEfrm(101, 500, false);
        CHECK(errorOf(g.waitReply(finishFourcc, g.sendSimple(finishFourcc, uuid))) == 0);
        CHECK(gFwDrains == drains + 1 && g.eemtCount == before + 2 && g.lastEemtErr != 0);
        gFwStall = false;
    }

    /* Drain with efin or ecfr -> reply with matching FourCC */
    {
        const uint64_t rFin = g.sendSimple(finishFourcc, uuid);
        GuestMsg repFin = g.waitReply(finishFourcc, rFin);
        int32_t err = -1; CHECK(paramS32(repFin.raw.data(), uint32_t(repFin.raw.size()), cc(",err"), err) && err == 0);
        const uint64_t rInv = g.sendSimple(cc("einv"), uuid);
        GuestMsg repInv = g.waitReply(cc("einv"), rInv);
        CHECK(paramS32(repInv.raw.data(), uint32_t(repInv.raw.size()), cc(",err"), err) && err == 0);
        g.sendSimple(cc("-enc"), uuid);
    }
    destroyAllSurfaces();
}

/* A binary property list of `n` bytes in a block of exactly that size, so that ASan sees each byte read past it. The trailer's
 * offsetSize, objects, top and table are the last arguments; `string` goes in after the magic. */
static bool readPlist(uint32_t n, const std::vector<uint8_t> &string, uint8_t offsetSize, uint64_t objects, uint64_t top, uint64_t table) {
    uint8_t *p = static_cast<uint8_t *>(calloc(1, n));
    CHECK(p);
    memcpy(p, "bplist00", 8);
    memcpy(p + 8, string.data(), string.size());
    if (table < n - 32) p[table] = 8;   /* the one object's offset */
    uint8_t *trailer = p + n - 32;
    trailer[6] = offsetSize;
    trailer[7] = 1;
    put64(trailer + 8, objects);
    put64(trailer + 16, top);
    put64(trailer + 24, table);
    char out[64] = "";
    const bool read = plistString(p, n, out, sizeof out);
    free(p);
    return read;
}

/* The guest's property lists: a well-formed one is read, a trailer or a length that leads out of it is refused. */
static void testPlistBounds() {
    CHECK(readPlist(48, {0x53, 'a', 'b', 'c'}, 1, 1, 0, 12));
    CHECK(readPlist(64, {0x5f, 0x10, 16, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p'}, 1, 1, 0, 28));
    /* table + objects * offsetSize wraps to 8 in 64 bits, and object 2^40 lies far outside */
    CHECK(!readPlist(48, {}, 8, uint64_t(1) << 61, uint64_t(1) << 40, 8));
    /* a long string's length, said to be 2^15 bytes itself, runs past the end */
    CHECK(!readPlist(48, {0x5f, 0x1f}, 1, 1, 0, 12));
    printf("vthost: property lists that lead out of the message are refused: ok\n");
}

/* A HEIC photo as VideoToolbox's guest half has it coded (the messages recorded from macOS's): tiles of 512x512 out of one surface. */
static void testVtTiles(GuestHarness &g) {
    sessionsGone();
    const uint8_t uuid[16] = {0x71};
    constexpr uint32_t W = 1300, H = 900;   /* 3 by 2 tiles; the last column 276 wide, the last row 388 high */
    g.resetStats();
    g.tiles.clear();
    gFwIntra = true;
    gFwPictures.clear();
    auto message = [&](uint32_t type, uint64_t &req) {
        std::vector<uint8_t> m(48, 0);
        req = g.nextReq++;
        put32(m.data(), 48); put32(m.data() + 4, cc("vtpv")); put32(m.data() + 8, type); put32(m.data() + 12, FlagRequest);
        memcpy(m.data() + 16, uuid, 16); put64(m.data() + 32, req);
        return m;
    };
    auto send = [&](const std::vector<uint8_t> &m, const uint32_t *surface) {
        CHECK(vt_host_message(g.host, m.data(), uint32_t(m.size()), surface, surface ? 1 : 0) == 0);
    };
    auto pair32 = [](uint32_t a, uint32_t b) { std::vector<uint8_t> v(8); put32(v.data(), a); put32(v.data() + 4, b); return v; };
    auto start = [&](uint32_t w, uint32_t h) {
        uint64_t req; auto m = message(cc("ests"), req);
        appendRawPara(m, cc(",twh"), cc("=32s"), pair32(w, h).data(), 8);
        send(m, nullptr);
        return errorOf(g.waitReply(cc("ests"), req));
    };
    auto prepare = [&](int32_t partial) {
        uint8_t b[96]; const uint64_t req = g.nextReq++;
        Writer w(b, sizeof b); w.header(cc("epti"), FlagRequest, uuid, req); w.s32(cc(",ept"), partial);
        CHECK(vt_host_message(g.host, b, w.size(), nullptr, 0) == 0);
        return errorOf(g.waitReply(cc("epti"), req));
    };
    auto tile = [&](int64_t n, uint32_t x, uint32_t y, uint32_t surface) {
        uint64_t req; auto m = message(cc("etil"), req);
        uint8_t til[8]; put64(til, uint64_t(n));
        appendRawPara(m, cc(",til"), cc("=s64"), til, 8);
        appendRawPara(m, cc(",uui"), cc("=uui"), uuid, 16);
        appendRawPara(m, cc(",tio"), cc("=32p"), pair32(x, y).data(), 8);
        appendRawPara(m, cc(",tia"), cc("=32s"), pair32(512, 512).data(), 8);
        send(m, &surface);
        const GuestMsg r = g.waitReply(cc("etil"), req);
        int32_t flags = -1;
        CHECK(paramS32(r.raw.data(), uint32_t(r.raw.size()), cc(",efl"), flags) && flags == (errorOf(r) ? 0 : 1));
        return errorOf(r);
    };
    auto complete = [&] { return errorOf(g.waitReply(cc("ecti"), g.sendSimple(cc("ecti"), uuid))); };
    auto closed = [&] { for (int i = 0; i < 400 && !gFwSessions.empty(); ++i) usleep(5000); return gFwSessions.empty() && gIovaMap.empty(); };

    {
        uint8_t b[128]; const uint64_t req = g.nextReq++;
        Writer w(b, sizeof b); w.header(cc("+enc"), FlagRequest, uuid, req); w.s32(cc(",cod"), int32_t(cc("hvc1")));
        CHECK(vt_host_message(g.host, b, w.size(), nullptr, 0) == 0);
        CHECK(errorOf(g.waitReply(cc("+enc"), req)) == 0);
    }
    /* Another size is refused (VideoToolbox then takes its software encoder), and so is a tile before the session. */
    CHECK(start(256, 256) != 0 && prepare(0) != 0 && tile(0, 0, 0, 800) != 0);
    CHECK(start(512, 512) == 0 && gFwSessions.empty());
    {
        std::lock_guard<std::mutex> lk(g.mu);
        unsigned sizes = 0, needs = 0;
        for (const auto &m : g.received) {
            Param p;
            if (m.h.type == cc("TEsa")) { ++sizes; CHECK(m.h.flags == FlagHostRequest && param(m.raw.data(), uint32_t(m.raw.size()), cc(",twh"), p) && p.type == cc("=32s") && be32(p.value) == 512 && param(m.raw.data(), uint32_t(m.raw.size()), cc(",pba"), p)); }
            if (m.h.type == cc("TEsr")) { ++needs; CHECK(m.h.flags == 0 && param(m.raw.data(), uint32_t(m.raw.size()), cc(",cba"), p) && param(m.raw.data(), uint32_t(m.raw.size()), cc(",ter"), p)); }
        }
        CHECK(sizes == 1 && needs == 1);
    }
    {
        const GuestMsg r = g.waitReply(cc("esup"), g.sendSimple(cc("esup"), uuid));
        CHECK(containsBytes(r.raw, reinterpret_cast<const uint8_t *>("Quality"), 7) && containsBytes(r.raw, reinterpret_cast<const uint8_t *>("YCbCrMatrix"), 11));
    }
    /* Quality 0.8 (a double, as a CFNumber is written) and BT.601, all at once as ImageIO does. */
    {
        static const uint8_t list[] = "bplist00" "\xd2\x01\x02\x03\x04" "\x57Quality" "\x5bYCbCrMatrix" "\x23\x3f\xe9\x99\x99\xa0\x00\x00\x00"
                                      "\x5bITU_R_601_4" "\x08\x0d\x15\x21\x2a";
        std::vector<uint8_t> v(list, list + sizeof list - 1);
        uint8_t trailer[32] = {}; trailer[6] = trailer[7] = 1; put64(trailer + 8, 5); put64(trailer + 24, 0x36);
        v.insert(v.end(), trailer, trailer + 32);
        uint64_t req; auto m = message(cc("emul"), req);
        appendRawPara(m, cc(",pro"), cc("=pls"), v.data(), uint32_t(v.size()));
        send(m, nullptr);
        CHECK(errorOf(g.waitReply(cc("emul"), req)) == 0);
    }
    CHECK(prepare(1) != 0 && prepare(0) == 0);
    /* The device gets its properties one after another, behind the answer: the colours' is the last one looked at here. */
    deviceIdle();
    CHECK(gFwSessions.size() == 1);
    CHECK((gFwQp & 0xff) == 18 && (gFwQp >> 8 & 0xff) == 18);
    CHECK(gFwSessions.begin()->second.sawSignalColorInfo == 0x37020206u);   /* full range, BT.601, described */
    FakeSurface *photo = createSurface(801, cc("420f"), W, H);
    const uint32_t closes = gSurfaceClientCloses;
    for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) photo->mem[photo->plane0Off + y * photo->stride + x] = uint8_t(x * 7 + y * 13 + (x >> 8) * 31);
    for (uint32_t y = 0; y < H / 2; ++y) for (uint32_t x = 0; x < W; ++x) photo->mem[photo->plane1Off + y * photo->stride + x] = uint8_t(x * 5 + y * 3 + 1);
    for (uint32_t n = 0; n < 6; ++n) CHECK(tile(n, n % 3 * 512, n / 3 * 512, 801) == 0);
    CHECK(complete() == 0);
    CHECK(g.tiles.size() == 6 && g.efdsCount == 1 && gFwPictures.size() == 6);
    for (uint32_t n = 0; n < 6; ++n) {
        CHECK(g.tiles[n].first == n && g.tiles[n].second == 0);
        const uint32_t x0 = n % 3 * 512, y0 = n / 3 * 512;
        const std::vector<uint8_t> &p = gFwPictures[n];
        CHECK(p.size() == 512 * 512 * 3 / 2);
        for (uint32_t y = 0; y < 512; ++y) for (uint32_t x = 0; x < 512; ++x) {
            const uint32_t sx = std::min(x0 + x, W - 1), sy = std::min(y0 + y, H - 1);
            CHECK(p[y * 512 + x] == photo->mem[photo->plane0Off + sy * photo->stride + sx]);
            if (y >= 256) continue;
            const uint32_t cx = x0 + x < W ? x0 + x : W - 2 + (x & 1), cy = std::min(y0 / 2 + y, H / 2 - 1);
            CHECK(p[512 * 512 + y * 512 + x] == photo->mem[photo->plane1Off + cy * photo->stride + cx]);
        }
    }
    /* The device goes with the photo; the session codes the next one, prepared again or not. */
    CHECK(closed());
    CHECK(prepare(0) == 0 && tile(6, 0, 0, 801) == 0 && complete() == 0 && closed());
    CHECK(tile(7, 0, 0, 801) == 0 && complete() == 0 && closed() && g.tiles.size() == 8 && g.tiles[7].second == 0);
    CHECK(vt_host_errors == 0);
    /* iOS has the photos out of a few surfaces, again and again: ours does not take their owner off, and codes one that lost it. */
    CHECK(gSurfaceClientCloses == closes && photo->refCount == 0 && !photo->ownerGone);
    {
        FakeSurface *lost = createSurface(803, cc("420f"), W, H);
        lost->ownerGone = true;
        const size_t before = g.tiles.size();
        CHECK(prepare(0) == 0 && tile(0, 0, 0, 803) == 0 && tile(1, 512, 0, 803) == 0 && complete() == 0 && closed());
        CHECK(g.tiles.size() == before + 2 && g.tiles[before].second == 0 && g.tiles[before + 1].second == 0 && lost->refCount == 0);
        g.tiles.resize(before);
        vt_host_errors = 0;
    }
    /* A place outside the photo and a surface of another format: that tile alone fails. */
    CHECK(prepare(0) == 0 && tile(8, 2048, 0, 801) != 0 && tile(9, 1, 0, 801) != 0);
    createSurface(802, cc("x420"), W, H);
    vt_host_tiles_broken = false;
    CHECK(tile(10, 0, 0, 802) != 0 && vt_host_tiles_broken && start(512, 512) != 0 && tile(11, 512, 0, 801) == 0 && complete() == 0 && closed() && g.tiles.size() == 9);
    /* A picture that needs another is not handed over as a tile. */
    gFwIntra = false;
    CHECK(prepare(0) == 0 && tile(0, 0, 0, 801) == 0 && tile(1, 512, 0, 801) == 0 && complete() == 0 && closed());
    CHECK(g.tiles.size() == 11 && g.tiles[9].second == 0 && g.tiles[10].second != 0);
    /* The device stops: each tile given is handed over as failed, the guest's waiting ones are answered, and the next photo works. */
    gFwIntra = gFwStall = true;
    vt_host_tiles_broken = false;
    CHECK(prepare(0) == 0);
    int32_t errors[7];
    for (uint32_t n = 0; n < 7; ++n) errors[n] = tile(20 + n, 0, 0, 801);
    CHECK(errors[0] == 0 && errors[3] == 0 && errors[4] != 0 && errors[6] != 0 && complete() == 0);
    CHECK(start(512, 512) != 0);   /* a session made now goes to software */
    CHECK(g.tiles.size() == 15 && g.tiles[11].second != 0 && g.tiles[14].second != 0);
    gFwStall = false;
    CHECK(closed() && prepare(0) == 0 && tile(30, 0, 0, 801) == 0 && complete() == 0 && g.tiles.back() == std::make_pair(int64_t(30), 0));
    /* The firmware says it failed (0x5000003, 2026-12-26 on the phone): the same, at once; and a photo after it works. */
    gFwStall = true;
    vt_host_tiles_broken = false;
    CHECK(closed() && prepare(0) == 0 && tile(31, 0, 0, 801) == 0 && tile(32, 512, 0, 801) == 0);
    {
        const auto began = std::chrono::steady_clock::now();
        const size_t before = g.tiles.size();
        IOLockLock(QcomIrisDeviceLock());
        struct qcom_iris_core *core = QcomIrisDeviceCore();
        for (unsigned i = 0; i < QcomIrisMaxSessions; ++i) if (core->sessions[i]) qcom_iris_session_fail(core->sessions[i], 0x5000003);
        IOLockUnlock(QcomIrisDeviceLock());
        CHECK(tile(33, 0, 0, 801) != 0 && complete() == 0 && vt_host_tiles_broken);
        CHECK(g.tiles.size() == before + 2 && g.tiles[before].second != 0 && g.tiles[before + 1].second != 0);
        CHECK(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(500));
    }
    gFwStall = false;
    CHECK(closed() && prepare(0) == 0 && tile(34, 0, 0, 801) == 0 && complete() == 0 && g.tiles.back() == std::make_pair(int64_t(34), 0));
    /* Taken down with tiles inside. */
    gFwStall = true;
    CHECK(closed() && prepare(0) == 0 && tile(40, 0, 0, 801) == 0);
    CHECK(errorOf(g.waitReply(cc("einv"), g.sendSimple(cc("einv"), uuid))) == 0);
    g.sendSimple(cc("-enc"), uuid);
    gFwStall = gFwIntra = false;
    CHECK(closed());
    vt_host_errors = 0;
    destroyAllSurfaces();
    printf("vthost: HEIC tiles (ests/esup/emul/epti/etil/TEcd/TEem/ecti, edges, quality, colours, refusals, a stopped device): ok\n");
}

int main(void) {
    testPlistBounds();

    /* 1. Direct IrisMedia iris-encoder verification */
    testDirectIrisEncoder();

    /* 2. Full VtHost + IrisMedia + IrisSession + IrisBuffers + HFI Gen2 roundtrip */
    CHECK(vt_host_available());
    GuestHarness g;
    g.host = vt_host_client_open(&g, GuestHarness::onHostSend, current_task(), proc_selfpid());
    CHECK(g.host != nullptr);

    /* Verify decs advertises all 4 codecs (avc1, hvc1, vp09, av01) */
    {
        uint8_t zero[16] = {};
        const uint64_t req = g.sendSimple(cc("decs"), zero);
        GuestMsg rep = g.waitReply(cc("decs"), req);
        Param dec;
        CHECK(param(rep.raw.data(), uint32_t(rep.raw.size()), cc(",dec"), dec));
        std::vector<uint8_t> raw(dec.value, dec.value + dec.size);
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videodecoder.iris.avc"), 32));
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videodecoder.iris.hevc"), 33));
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videodecoder.iris.vp9"), 32));
        CHECK(containsBytes(raw, reinterpret_cast<const uint8_t *>("com.unixnu.videodecoder.iris.av1"), 32));
    }

    /* 2a. AV1 Decode: 8-bit NV12 (with av1C configOBUs + NOSHOW recycle) + 10-bit P010 (with dup OBU_SEQ_HDR dedup) */
    {
        /* av1C: marker=1/ver=1 (0x81), seq_profile=0/level=8 (0x08), tier=0/high_bd=0/12b=0/mono=0/subx=1/suby=1 (0x0c), rsv=0 + OBU_SEQUENCE_HEADER */
        const std::vector<uint8_t> av1c8 = {0x81, 0x08, 0x0c, 0x00, 0x0a, 0x04, 0x00, 0x00, 0x00, 0x00};
        const std::vector<uint8_t> av1FrameNoSeq = {0x32, 0x04, 0x11, 0x22, 0x33, 0x44}; /* OBU_FRAME */
        testVtDecode(g, cc("av01"), 1920, 1080, false, cc("av1C"), av1c8, av1FrameNoSeq, av1FrameNoSeq, true, false);

        /* 10-bit av1C: high_bitdepth=1 -> byte[2] = 0x4c */
        const std::vector<uint8_t> av1c10 = {0x81, 0x08, 0x4c, 0x00, 0x0a, 0x04, 0x00, 0x00, 0x00, 0x00};
        const std::vector<uint8_t> av1FrameWithSeq = {0x0a, 0x02, 0x00, 0x00, 0x32, 0x02, 0xaa, 0xbb};
        testVtDecode(g, cc("av01"), 1920, 1080, true, cc("av1C"), av1c10, av1FrameWithSeq, av1FrameNoSeq, true, true);
        printf("vthost: AV1 decode (8-bit NV12 + 10-bit P010, av1C configOBUs dedup, OPSC, NOSHOW recycle): ok\n");
    }

    /* 2b. VP9 Decode: 8-bit NV12 & 10-bit P010 + NOSHOW recycle */
    {
        /* vpcC: version=1, flags=0 (4 bytes), profile=0 (8-bit) or 2 (10-bit), level=41, bitDepth<<4 */
        const std::vector<uint8_t> vpcc8 = {1, 0, 0, 0, 0, 41, 0x80, 1, 1, 1, 0, 0};
        const std::vector<uint8_t> vpcc10 = {1, 0, 0, 0, 2, 41, 0xa0, 1, 1, 1, 0, 0};
        const std::vector<uint8_t> vp9Key = {0x82, 0x49, 0x83, 0x42, 0x00, 0x01, 0x02, 0x03};
        const std::vector<uint8_t> vp9Inter = {0x86, 0x01, 0x02, 0x03, 0x04};
        testVtDecode(g, cc("vp09"), 1280, 720, false, cc("vpcC"), vpcc8, vp9Key, vp9Inter, true);
        testVtDecode(g, cc("vp09"), 1280, 720, true, cc("vpcC"), vpcc10, vp9Key, vp9Inter, true);
        printf("vthost: VP9 decode (8-bit NV12 + 10-bit P010, vpcC, NOSHOW recycle): ok\n");
    }

    /* 2c. H.264 Decode (avc1 / avcC) */
    {
        std::vector<uint8_t> avcc = {1, 0x64, 0x00, 0x28, 0xff, 0xe1, 0, uint8_t(sizeof kH264Sps)};
        avcc.insert(avcc.end(), kH264Sps, kH264Sps + sizeof kH264Sps);
        avcc.push_back(1); avcc.push_back(0); avcc.push_back(uint8_t(sizeof kH264Pps));
        avcc.insert(avcc.end(), kH264Pps, kH264Pps + sizeof kH264Pps);
        std::vector<uint8_t> idr(4 + sizeof kH264Idr);
        put32(idr.data(), sizeof kH264Idr); memcpy(idr.data() + 4, kH264Idr, sizeof kH264Idr);
        std::vector<uint8_t> nonIdr(4 + sizeof kH264NonIdr);
        put32(nonIdr.data(), sizeof kH264NonIdr); memcpy(nonIdr.data() + 4, kH264NonIdr, sizeof kH264NonIdr);
        testVtDecode(g, cc("avc1"), 1920, 1080, false, cc("avcC"), avcc, idr, nonIdr, false);
        printf("vthost: H.264 decode (avc1/avcC, NV12, drain/resume): ok\n");
    }

    /* 2d. HEVC Decode (hvc1 / hvcC, 8-bit NV12 & 10-bit P010) */
    {
        auto makeHvcc = [](bool tenBit) {
            std::vector<uint8_t> h(23, 0);
            h[0] = 1; h[1] = tenBit ? 2 : 1; h[12] = 120;
            h[16] = 0xfd; /* chroma=1 (4:2:0) */
            h[17] = tenBit ? 0xfa : 0xf8; /* lumaDepthMinus8 = 2 or 0 */
            h[18] = tenBit ? 0xfa : 0xf8;
            h[21] = 0x0f; /* 4-byte NAL length */
            h[22] = 3;
            auto addArr = [&](uint8_t type, const uint8_t *nal, size_t n) {
                h.push_back(uint8_t(0x80 | type)); h.push_back(0); h.push_back(1);
                h.push_back(uint8_t(n >> 8)); h.push_back(uint8_t(n));
                h.insert(h.end(), nal, nal + n);
            };
            addArr(32, kHevcVps, sizeof kHevcVps);
            addArr(33, kHevcSpsEpb, sizeof kHevcSpsEpb);
            addArr(34, kHevcPps, sizeof kHevcPps);
            return h;
        };
        std::vector<uint8_t> idr(4 + sizeof kHevcIdr);
        put32(idr.data(), sizeof kHevcIdr); memcpy(idr.data() + 4, kHevcIdr, sizeof kHevcIdr);
        std::vector<uint8_t> trail(4 + sizeof kHevcTrail);
        put32(trail.data(), sizeof kHevcTrail); memcpy(trail.data() + 4, kHevcTrail, sizeof kHevcTrail);
        testVtDecode(g, cc("hvc1"), 1920, 1080, false, cc("hvcC"), makeHvcc(false), idr, trail, false);
        testVtDecode(g, cc("hvc1"), 1920, 1080, true, cc("hvcC"), makeHvcc(true), idr, trail, false);
        printf("vthost: HEVC decode (8-bit NV12 + 10-bit P010, hvcC, HFI_PROP_TIER preserved): ok\n");
    }

    /* 3a. H.264 Encode roundtrip (1920x1080, scanline=1088, ForceKeyFrame, multi-chunk Eemt, efin, LRU SurfaceRelease) */
    testVtEncode(g, cc("avc1"), 1920, 1080, cc("efin"));
    printf("vthost: H.264 encode (encs/+enc/esup/ecop/eset/esta/efrm/ForceKeyFrame/avcC/multi-chunk Eemt/efin/LRU/einv/-enc): ok\n");

    /* 3b. HEVC Encode roundtrip (1280x720, scanline=736, EPB-stripped hvcC general_level_idc, ecfr) */
    testVtEncode(g, cc("hvc1"), 1280, 720, cc("ecfr"));
    printf("vthost: HEVC encode (encs/+enc/esup/ecop/eset/esta/efrm/EPB hvcC/Eemt/ecfr/einv/-enc): ok\n");

    /* 3c. The tiles of a HEIC photo */
    testVtTiles(g);

    /* 3d. Concurrent decoder + encoder on separate device sinks (device 0 + device 1), no cross-talk or eviction */
    {
        g.resetStats();
        g.poolFormat = 875704438;
        g.poolWidth = 640; g.poolHeight = 480;
        gNextDecBitDepth = (8u << 16) | 8u;
        gNextEmitNoshowOnce = false;
        uint8_t decUuid[16] = {0xD1}, encUuid[16] = {0xE1};

        /* Open & start encoder */
        {
            uint8_t buf[128]; uint64_t req = g.nextReq++;
            Writer wr(buf, sizeof buf); wr.header(cc("+enc"), FlagRequest, encUuid, req); wr.s32(cc(",cod"), int32_t(cc("avc1")));
            CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
            g.waitReply(cc("+enc"), req);
            uint8_t vdi[8]; put32(vdi, 640); put32(vdi + 4, 480);
            std::vector<uint8_t> msg(48, 0); req = g.nextReq++;
            put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
            put32(msg.data() + 8, cc("esta")); put32(msg.data() + 12, FlagRequest);
            memcpy(msg.data() + 16, encUuid, 16); put64(msg.data() + 32, req);
            appendRawPara(msg, cc(",vdi"), cc("=dat"), vdi, 8);
            CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
            GuestMsg rep = g.waitReply(cc("esta"), req);
            int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
        }
        /* Open & start H.264 decoder concurrently */
        {
            uint8_t buf[128]; uint64_t req = g.nextReq++;
            Writer wr(buf, sizeof buf); wr.header(cc("+dec"), FlagRequest, decUuid, req); wr.s32(cc(",cod"), int32_t(cc("avc1")));
            CHECK(vt_host_message(g.host, buf, wr.size(), nullptr, 0) == 0);
            g.waitReply(cc("+dec"), req);
            std::vector<uint8_t> avcc = {1, 0x64, 0x00, 0x28, 0xff, 0xe1, 0, uint8_t(sizeof kH264Sps)};
            avcc.insert(avcc.end(), kH264Sps, kH264Sps + sizeof kH264Sps);
            avcc.push_back(1); avcc.push_back(0); avcc.push_back(uint8_t(sizeof kH264Pps));
            avcc.insert(avcc.end(), kH264Pps, kH264Pps + sizeof kH264Pps);
            auto fds = makeImageDesc(cc("avc1"), 640, 480, cc("avcC"), avcc.data(), uint32_t(avcc.size()));
            std::vector<uint8_t> msg(48, 0); req = g.nextReq++;
            put32(msg.data(), 48); put32(msg.data() + 4, cc("vtpv"));
            put32(msg.data() + 8, cc("dsta")); put32(msg.data() + 12, FlagRequest);
            memcpy(msg.data() + 16, decUuid, 16); put64(msg.data() + 32, req);
            appendRawPara(msg, cc(",fds"), cc("=fds"), fds.data(), uint32_t(fds.size()));
            CHECK(vt_host_message(g.host, msg.data(), uint32_t(msg.size()), nullptr, 0) == 0);
            GuestMsg rep = g.waitReply(cc("dsta"), req);
            int32_t err = -1; CHECK(paramS32(rep.raw.data(), uint32_t(rep.raw.size()), cc(",err"), err) && err == 0);
        }
        /* Submit 1 decode frame AND 1 encode frame concurrently */
        {
            std::vector<uint8_t> idr(4 + sizeof kH264Idr);
            put32(idr.data(), sizeof kH264Idr); memcpy(idr.data() + 4, kH264Idr, sizeof kH264Idr);
            auto sbuf = makeSampleBuf(idr.data(), uint32_t(idr.size()));
            std::vector<uint8_t> dmsg(48, 0); uint64_t dreq = g.nextReq++;
            put32(dmsg.data(), 48); put32(dmsg.data() + 4, cc("vtpv"));
            put32(dmsg.data() + 8, cc("dfrm")); put32(dmsg.data() + 12, FlagRequest);
            memcpy(dmsg.data() + 16, decUuid, 16); put64(dmsg.data() + 32, dreq);
            uint8_t fb[8]; put64(fb, 1); uint8_t fl[4]; put32(fl, 1);
            appendRawPara(dmsg, cc(",frm"), cc("=s64"), fb, 8);
            appendRawPara(dmsg, cc(",dfl"), cc("=s32"), fl, 4);
            appendRawPara(dmsg, cc(",sbf"), cc("=sbf"), sbuf.data(), uint32_t(sbuf.size()));
            CHECK(vt_host_message(g.host, dmsg.data(), uint32_t(dmsg.size()), nullptr, 0) == 0);

            createSurface(777, 875704438, 640, 480, false);
            std::vector<uint8_t> emsg(48, 0); uint64_t ereq = g.nextReq++;
            put32(emsg.data(), 48); put32(emsg.data() + 4, cc("vtpv"));
            put32(emsg.data() + 8, cc("efrm")); put32(emsg.data() + 12, FlagRequest);
            memcpy(emsg.data() + 16, encUuid, 16); put64(emsg.data() + 32, ereq);
            uint8_t pts[24] = {}; put64(pts, 1000); put32(pts + 8, 60000); put32(pts + 12, 1);
            uint8_t fu[16] = {1}; uint32_t sid = 777;
            appendRawPara(emsg, cc(",frm"), cc("=s64"), fb, 8);
            appendRawPara(emsg, cc(",pts"), cc("=dat"), pts, 24);
            appendRawPara(emsg, cc(",uui"), cc("=uui"), fu, 16);
            CHECK(vt_host_message(g.host, emsg.data(), uint32_t(emsg.size()), &sid, 1) == 0);

            g.waitCondition([&] { return g.demtCount >= 1 && g.eemtCount >= 1; });
        }
        uint64_t r1 = g.sendSimple(cc("dinv"), decUuid); g.waitReply(cc("dinv"), r1); g.sendSimple(cc("-dec"), decUuid);
        uint64_t r2 = g.sendSimple(cc("einv"), encUuid); g.waitReply(cc("einv"), r2); g.sendSimple(cc("-enc"), encUuid);
        destroyAllSurfaces();
        CHECK(gIovaMap.empty());
        printf("vthost: concurrent decode + encode dual-sink isolation & zero-leak teardown: ok\n");
    }

    vt_host_client_close(g.host);
    stopFwThread();
    CHECK(vt_host_errors == 0);
    printf("vthost_host: ALL 4 DECODE + 2 ENCODE CODECS END-TO-END ASAN+UBSAN PASS (errors=%u)\n", vt_host_errors);
    return 0;
}
