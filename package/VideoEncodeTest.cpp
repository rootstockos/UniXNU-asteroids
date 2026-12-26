/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The kernel's encode test (video=4 video-encode=1, VideoProbe.cpp; only in kernels built with UNIXNU_VIDEO_ENCODE_TEST=1): can the VPU
 * code the tiles of a HEIC photo? One 512x512 tile through the iris encoder device (drivers/QcomIris kernel/IrisMedia.h), then the 48 of
 * a 12 megapixel picture in one session: HEVC, intra pictures alone, one fixed QP (video-encode-qp=N, default 26), the parameter sets once
 * with the first. When not all came back as IDR pictures, the 48 again with a sync frame requested before each. The one tile first as the
 * vendor's driver sets it up, then, when it fails, in other modes; when all fail, the first again and what the VPU's bus logged. The SMMU's
 * and the firmware's own word on a failure before the session goes away (VideoProbe.cpp). The times, and the coded tiles through the log's
 * export region (BootLog.c) to scripts/check-video-encode-test.m on the Mac, which decodes and compares them. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "IrisMedia.h"
#include "VideoEncodeTest.h"
extern "C" {
extern volatile uint32_t iris_media_stats[14];
extern uint32_t qcom_iris_encoder_setup, qcom_iris_encoder_failed[4], qcom_iris_encoder_drained;   // QcomIrisSession.h
void asteroids_video_fault(const char *when, bool bus);
int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset, const void *data, uint32_t size);
}

namespace {
/* The part of the 64-bit V4L2 interface an encoder client uses, as IrisMedia.cpp has it. */
enum : uint32_t {
    GFmt = 4, SFmt = 5, Reqbufs = 8, Streamon = 18, Streamoff = 19, SCtrl = 28, EncoderCmd = 77, CmdStop = 1,
    Capture = 9, Output = 10, UserPtr = 2, FlagError = 0x40, FourccHevc = 0x43564548, FourccNv12 = 0x3231564e, FullRange = 1,
    KindError = 0, KindBuffer = 1, KindEvent = 2, EventEos = 2,
    BFrames = 0x009909ca, GopSize = 0x009909cb, FrameRc = 0x009909d7, HeaderMode = 0x009909d8, ForceKeyFrame = 0x009909e5,
    HevcIQp = 0x00990b5a, HevcPQp = 0x00990b5b, HevcBQp = 0x00990b5c, HeaderJoined = 1,
};
struct Buffer {
    uint32_t index, type, bytesused, flags, field, pad0;
    int64_t sec, usec;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    uint64_t m;
    uint32_t length, reserved2, request_fd, pad1;
    struct {uint32_t bytesused, length; uint64_t m; uint32_t data_offset, reserved[11];} plane;
};
static_assert(sizeof(Buffer) == 88 + 64, "v4l2_buffer + v4l2_plane");
struct Format {
    uint32_t type, pad, width, height, pixelformat, field, colorspace;
    struct {uint32_t sizeimage, bytesperline; uint16_t reserved[6];} planes[8];
    uint8_t num_planes, flags, ycbcr, quantization, rest[208 - 28 - 160 - 4];
};
static_assert(sizeof(Format) == 208, "v4l2_format");

constexpr unsigned kInputs = 4, kCaptures = 6, kEvents = 48;
constexpr uint32_t kFileBytes = 24u << 20, kPictureBytes = VideoEncodeTiles * VideoEncodeTileBytes;
constexpr uint32_t kDataAt = sizeof(VideoEncodeHeader) + VideoEncodeMaxRuns * sizeof(VideoEncodeRun) + VideoEncodeMaxUnits * sizeof(VideoEncodeUnit);
struct Event {uint32_t kind, session, value; uint64_t time; Buffer buffer;};
struct Test {
    IOLock *lock;
    Event events[kEvents];
    unsigned head, tail;
    bool lost;
    uint32_t session, qp;
    uint8_t *picture, *file;       /* the tiles one after the other; the result: header, runs, units, bytes */
    VideoEncodeHeader result;
    VideoEncodeRun runs[VideoEncodeMaxRuns];
    VideoEncodeUnit units[VideoEncodeMaxUnits];
    IOBufferMemoryDescriptor *in[kInputs], *out[kCaptures];
    bool busy[kInputs];
    uint32_t inSize, outSize, next, fed[VideoEncodeTiles];
    uint64_t begin;
};

/* On the device's event thread, no lock of it held. */
void sink(void *context, const uint8_t *bytes, uint32_t size)
{
    Test &t = *static_cast<Test *>(context);
    Event e = {};
    e.time = mach_absolute_time();
    memcpy(&e.kind, bytes, 4);
    memcpy(&e.session, bytes + 4, 4);
    if (e.kind == KindBuffer && size >= 8 + sizeof e.buffer) memcpy(&e.buffer, bytes + 8, sizeof e.buffer);
    else if (e.kind == KindEvent && size >= 12) memcpy(&e.value, bytes + 8, 4);
    IOLockLock(t.lock);
    if (t.head - t.tail == kEvents) t.lost = true;
    else t.events[t.head++ % kEvents] = e;
    IOLockWakeup(t.lock, &t.head, true);
    IOLockUnlock(t.lock);
}
bool nextEvent(Test &t, Event &e, unsigned ms)
{
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    IOLockLock(t.lock);
    while (t.head == t.tail && mach_absolute_time() < deadline) IOLockSleepDeadline(t.lock, &t.head, deadline, THREAD_UNINT);
    const bool got = t.head != t.tail && !t.lost;
    if (got) e = t.events[t.tail++ % kEvents];
    IOLockUnlock(t.lock);
    return got;
}
uint32_t since(const Test &t, uint64_t time)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(time - t.begin, &ns);
    return (uint32_t)(ns / 1000);
}
int control(Test &t, uint32_t code, void *payload, uint32_t size) {return iris_media_ioctl(IrisMediaEncoder, t.session, code, payload, size, size);}
int set(Test &t, uint32_t id, uint32_t value)
{
    uint32_t c[2] = {id, value};
    const int rc = control(t, SCtrl, c, sizeof c);
    if (rc) IOLog("[video] encode: control %x = %u refused, %d\n", id, value, rc);
    return rc;
}
IOBufferMemoryDescriptor *memory(uint32_t bytes)
{
    return IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPageable,
                                                       (bytes + 16383u) & ~16383u, 16384);
}
int queue(Test &t, uint32_t type, unsigned index, uint32_t used, uint32_t length, IOMemoryDescriptor *m, int64_t stamp)
{
    Buffer b = {};
    b.index = index; b.type = type; b.memory = UserPtr; b.length = 1; b.sec = stamp;
    b.plane.bytesused = used; b.plane.length = length; b.plane.m = index;
    return iris_media_qbuf(IrisMediaEncoder, t.session, &b, m);
}
/* Every free picture buffer gets the next tile, copied as a photo's would be; its number is the time stamp. */
int feed(Test &t, const VideoEncodeRun &r)
{
    for (unsigned i = 0; i < kInputs && t.next < r.tiles; ++i) {
        if (t.busy[i]) continue;
        t.fed[t.next] = since(t, mach_absolute_time());
        memcpy(t.in[i]->getBytesNoCopy(), t.picture + t.next * VideoEncodeTileBytes, VideoEncodeTileBytes);
        if (r.forced) if (const int rc = set(t, ForceKeyFrame, 1)) return rc;
        if (const int rc = queue(t, Output, i, VideoEncodeTileBytes, t.inSize, t.in[i], t.next)) return rc;
        t.busy[i] = true;
        ++t.next;
    }
    return 0;
}
/* The NAL unit types of an Annex B unit, a bit each (VideoEncodeUnit.nals). */
uint32_t nalTypes(const uint8_t *p, uint32_t size)
{
    uint32_t types = 0;
    for (uint32_t i = 0; i + 3 < size; ++i) {
        if (p[i] || p[i + 1] || p[i + 2] != 1) continue;
        const unsigned type = p[i + 3] >> 1 & 63;
        if (type < 24) types |= 1u << type;
        else if (type >= 32 && type <= 34) types |= 1u << (type - 8);
        i += 3;
    }
    return types;
}
constexpr uint32_t kSlices = 0xffffff, kIdr = 1u << 19 | 1u << 20, kSets = 7u << 24;

/* One coded tile into the result. The VPU wrote past the CPU's caches: the lines over the buffer are dropped before it is read. */
int keep(Test &t, unsigned run, const Event &e)
{
    VideoEncodeRun &r = t.runs[run];
    const Buffer &b = e.buffer;
    const uint32_t size = b.plane.bytesused;
    if (size > t.outSize || t.result.units >= VideoEncodeMaxUnits || size > kFileBytes - kDataAt - t.result.bytes) return -1;
    t.out[b.index]->performOperation(kIOMemoryIncoherentIOFlush, 0, t.outSize);
    uint8_t *to = t.file + kDataAt + t.result.bytes;
    memcpy(to, t.out[b.index]->getBytesNoCopy(), size);
    VideoEncodeUnit &u = t.units[t.result.units++];
    u.run = run; u.tile = (uint32_t)b.sec; u.offset = t.result.bytes; u.size = size; u.flags = b.flags;
    u.nals = nalTypes(to, size);
    u.fed = u.tile < VideoEncodeTiles ? t.fed[u.tile] : 0;
    u.done = since(t, e.time);
    t.result.bytes += size;
    ++r.got;
    if ((u.nals & kIdr) && !(u.nals & kSlices & ~kIdr)) ++r.idr;
    if (u.nals & kSets) ++r.sets;
    r.microseconds = u.done;
    if (r.got <= 3 || (b.flags & FlagError))
        IOLog("[video] encode: tile %u is %u bytes, flags %x, NAL units %08x, %u us to %u us\n", u.tile, size, b.flags, u.nals, u.fed, u.done);
    return 0;
}
/* 0 when every tile came back and the drain ended, else the step that failed. */
int encode(Test &t, unsigned run, int &rc)
{
    VideoEncodeRun &r = t.runs[run];
    if ((rc = iris_media_open(IrisMediaEncoder, &t.session))) return 1;
    Format f = {};
    f.type = Output; f.width = f.height = VideoEncodeTile; f.pixelformat = FourccNv12; f.quantization = FullRange;
    f.planes[0].bytesperline = VideoEncodeTile;
    if ((rc = control(t, SFmt, &f, sizeof f))) return 2;
    if (f.planes[0].bytesperline != VideoEncodeTile || f.height != VideoEncodeTile) return 3;   /* the tiles go in as they are drawn */
    f = {};
    f.type = Capture; f.width = f.height = VideoEncodeTile; f.pixelformat = FourccHevc;
    if ((rc = control(t, SFmt, &f, sizeof f))) return 4;
    if ((rc = set(t, FrameRc, 0)) || (rc = set(t, HevcIQp, t.qp)) || (rc = set(t, HevcPQp, t.qp)) || (rc = set(t, HevcBQp, t.qp)) ||
        (rc = set(t, GopSize, 0)) || (rc = set(t, BFrames, 0)) || (rc = set(t, HeaderMode, HeaderJoined))) return 5;
    f = {}; f.type = Output;
    if ((rc = control(t, GFmt, &f, sizeof f))) return 6;
    t.inSize = f.planes[0].sizeimage;
    f = {}; f.type = Capture;
    if ((rc = control(t, GFmt, &f, sizeof f))) return 6;
    t.outSize = f.planes[0].sizeimage;
    if (t.inSize < VideoEncodeTileBytes || !t.outSize) return 7;
    uint32_t inputs[5] = {kInputs, Output, UserPtr}, captures[5] = {kCaptures, Capture, UserPtr}, type = Output;
    if ((rc = control(t, Reqbufs, inputs, sizeof inputs)) || (rc = control(t, Reqbufs, captures, sizeof captures))) return 8;
    if (inputs[0] != kInputs || captures[0] != kCaptures) return 8;
    for (auto &m : t.in) if (!(m = memory(t.inSize))) return 9;
    for (auto &m : t.out) if (!(m = memory(t.outSize))) return 9;
    for (unsigned i = 0; i < kCaptures; ++i) if ((rc = queue(t, Capture, i, 0, t.outSize, t.out[i], 0))) return 10;
    if ((rc = control(t, Streamon, &type, sizeof type))) return 11;
    type = Capture;
    if ((rc = control(t, Streamon, &type, sizeof type))) return 12;
    IOLog("[video] encode: %u tiles, both ports on, buffers of %u and %u bytes\n", r.tiles, t.inSize, t.outSize);
    t.begin = mach_absolute_time();
    if ((rc = feed(t, r))) return 13;
    for (bool draining = false;;) {
        if (!draining && t.next == r.tiles) {
            uint32_t stop[10] = {CmdStop};   /* struct v4l2_encoder_cmd */
            if ((rc = control(t, EncoderCmd, stop, sizeof stop))) return 14;
            draining = true;
        }
        Event e;
        if (!nextEvent(t, e, 3000)) {
            if (r.got < r.tiles) return 15;
            IOLog("[video] encode: all tiles came, the end of the stream did not\n");
            return 0;
        }
        if (e.session != t.session) continue;
        if (e.kind == KindError) return 16;
        if (e.kind == KindEvent) {
            if (e.value == EventEos) return r.got == r.tiles ? 0 : 17;
        } else if (e.buffer.type == Output) {
            if (e.buffer.index < kInputs) t.busy[e.buffer.index] = false;
            if (e.buffer.flags & FlagError) ++r.errors;
            if ((rc = feed(t, r))) return 13;
        } else if (e.buffer.index < kCaptures) {
            if (!e.buffer.plane.bytesused) IOLog("[video] encode: an empty buffer, flags %x, after %u tiles\n", e.buffer.flags, r.got);
            if ((e.buffer.flags & FlagError) && (e.buffer.plane.bytesused || r.got < r.tiles)) ++r.errors;
            if (e.buffer.plane.bytesused) if ((rc = keep(t, run, e))) return 18;
            if (r.got < r.tiles) if ((rc = queue(t, Capture, e.buffer.index, 0, t.outSize, t.out[e.buffer.index], 0))) return 19;
        }
    }
}
bool run(Test &t, uint32_t tiles, bool forced, uint32_t setup, bool bus = false)
{
    if (t.result.runs == VideoEncodeMaxRuns) return false;
    qcom_iris_encoder_setup = setup;
    qcom_iris_encoder_drained = 0;
    const unsigned n = t.result.runs++;
    VideoEncodeRun &r = t.runs[n];
    r = {};
    r.tiles = tiles; r.forced = forced; r.setup = setup; r.firstUnit = t.result.units;
    IOLockLock(t.lock);
    t.head = t.tail = 0;
    t.lost = false;
    IOLockUnlock(t.lock);
    t.session = t.next = 0;
    for (bool &b : t.busy) b = false;
    int rc = 0;
    const uint32_t failures = iris_media_stats[4];
    r.step = (uint32_t)encode(t, n, rc);
    r.rc = (uint32_t)rc;
    if (iris_media_stats[4] != failures) r.firmware = iris_media_stats[5];
    IOLog("[video] encode: the drain's answer %x\n", qcom_iris_encoder_drained);
    if (r.step) {
        IOLog("[video] encode: last packet %x flags %x port %x payload %x\n", qcom_iris_encoder_failed[0], qcom_iris_encoder_failed[1],
              qcom_iris_encoder_failed[2], qcom_iris_encoder_failed[3]);
        asteroids_video_fault("encode, before the close", bus);
    }
    if (t.session) {
        uint32_t type = Output;
        (void)control(t, Streamoff, &type, sizeof type);
        type = Capture;
        (void)control(t, Streamoff, &type, sizeof type);
        iris_media_close(IrisMediaEncoder, t.session);
    }
    for (auto &m : t.in) OSSafeReleaseNULL(m);
    for (auto &m : t.out) OSSafeReleaseNULL(m);
    if (r.step) IOSleep(2000);   // the core's recovery
    IOLog("[video] encode: setup %u, %u tiles%s: step %u rc %d firmware %x, %u coded, %u IDR, %u with parameter sets, %u errors, %u us\n", setup, tiles,
          forced ? ", sync frames asked for" : "", r.step, rc, r.firmware, r.got, r.idr, r.sets, r.errors, r.microseconds);
    return !r.step && !r.errors;
}
/* The tables go right before the bytes, so the file is one piece. */
int hand(Test &t)
{
    const uint32_t runs = t.result.runs * (uint32_t)sizeof(VideoEncodeRun), units = t.result.units * (uint32_t)sizeof(VideoEncodeUnit);
    const uint32_t tables = (uint32_t)sizeof t.result + runs + units, total = tables + t.result.bytes;
    uint8_t *start = t.file + kDataAt - tables;
    memcpy(start, &t.result, sizeof t.result);
    memcpy(start + sizeof t.result, t.runs, runs);
    memcpy(start + sizeof t.result + runs, t.units, units);
    for (uint32_t at = 0; at < total;) {
        const uint32_t piece = total - at < (1u << 20) ? total - at : 1u << 20;
        if (const int rc = boot_log_export_put((uint32_t)VideoEncodeGeneration, total, at, start + at, piece)) return rc;
        at += piece;
    }
    return 0;
}
}  // namespace

bool videoEncodeTest(char *summary, size_t size)
{
    static Test *test;   // kept: the device's event thread may hold its address
    if (!test) test = IOMallocType(Test);
    Test &t = *test;
    if (!t.lock) t.lock = IOLockAlloc();
    t.result = {};
    memcpy(t.result.magic, "IRE1", 4);
    t.qp = 26;
    PE_parse_boot_argn("video-encode-qp", &t.qp, sizeof t.qp);
    if (t.qp < 1 || t.qp > 51) t.qp = 26;
    t.result.version = 1; t.result.tile = VideoEncodeTile; t.result.columns = VideoEncodeColumns; t.result.rows = VideoEncodeRows; t.result.qp = t.qp;
    t.picture = static_cast<uint8_t *>(IOMallocData(kPictureBytes));
    t.file = static_cast<uint8_t *>(IOMallocData(kFileBytes));
    bool ok = false;
    if (t.picture && t.file) {
        for (unsigned i = 0; i < VideoEncodeTiles; ++i) videoEncodeDraw(i, t.picture + i * VideoEncodeTileBytes);
        iris_media_set_sink(IrisMediaEncoder, sink, &t);
        static const uint32_t setups[] = {7, 7 + 8, 0};   // QcomIrisEncode*
        uint32_t setup = 0, tried = 0;
        while (!ok && tried < sizeof setups / sizeof *setups) ok = run(t, 1, false, setup = setups[tried++]);
        if (ok) {
            ok = run(t, VideoEncodeTiles, false, setup);
            if (ok && t.runs[t.result.runs - 1].idr != VideoEncodeTiles) ok = run(t, VideoEncodeTiles, true, setup);
            if (ok && setup == 7) (void)run(t, VideoEncodeTiles, false, 7 + 8);   // the times of one stage
        } else {
            (void)run(t, 1, false, setups[0], true);
        }
        const VideoEncodeRun &r = t.runs[t.result.runs - 1];   // the last
        const int stored = hand(t);
        snprintf(summary, size, "encode: run %u step %u rc %d fw %x, %u/%u tiles %u IDR %u sets %u err, %u us, %u bytes, export %d", t.result.runs,
                 r.step, (int)r.rc, r.firmware, r.got, r.tiles, r.idr, r.sets, r.errors, r.microseconds, t.result.bytes, stored);
    } else {
        snprintf(summary, size, "encode: no memory");
    }
    IOLog("[video] %s\n", summary);
    if (ok) (void)run(t, 1, false, 0);   // for the log alone: as the pinned driver sets it up
    iris_media_set_sink(IrisMediaEncoder, nullptr, nullptr);
    IOLog("[video] encode: device opened %u closed %u failed %u error %x in %u out %u coded %u errors %u ioctl %x\n", iris_media_stats[0],
          iris_media_stats[1], iris_media_stats[4], iris_media_stats[5], iris_media_stats[9], iris_media_stats[10], iris_media_stats[11],
          iris_media_stats[12], iris_media_stats[13]);
    if (t.picture) IOFreeData(t.picture, kPictureBytes);
    if (t.file) IOFreeData(t.file, kFileBytes);
    t.picture = t.file = nullptr;
    return ok;
}
