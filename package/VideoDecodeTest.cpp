/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The kernel's decode test (video=4, VideoProbe.cpp): one H.264 or HEVC clip through the iris decoder device (drivers/QcomIris
 * kernel/IrisMedia.h), as the VideoToolbox host will drive it, each picture's checksum against the one a Mac computed for it
 * (scripts/make-video-test-clip.swift, which describes the file). The clip is only in images built with UNIXNU_VIDEO_TEST_CLIP. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/crc.h>
#include "IrisMedia.h"
#include "VideoDecodeTest.h"
extern "C" {
int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);
extern volatile uint32_t iris_media_stats[14];
}

namespace {
const char kClip[] = "/private/var/ngpu/firmware/video-test/clip.bin";
/* The part of the 64-bit V4L2 interface a decoder client uses, as IrisMedia.cpp and VtHost.cpp have it. */
enum : uint32_t {
    GFmt = 4, SFmt = 5, Reqbufs = 8, Streamon = 18, Streamoff = 19, DecoderCmd = 96,
    Capture = 9, Output = 10, UserPtr = 2, FlagError = 0x40, FourccH264 = 0x34363248, FourccHevc = 0x43564548,
    KindError = 0, KindBuffer = 1, KindEvent = 2, EventEos = 2, EventSourceChange = 5,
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
    uint8_t rest[208 - 28 - 160];
};
static_assert(sizeof(Format) == 208, "v4l2_format");
struct Header {char magic[4], codec[4]; uint32_t width, height, count;};
struct Unit {uint32_t size, display, crc;};   /* crc: of picture i in display order */

constexpr unsigned kInputs = 3, kCaptures = 32, kEvents = 64;
struct Event {uint32_t kind, session, value; Buffer buffer;};
struct Test {
    IOLock *lock;
    Event events[kEvents];
    unsigned head, tail;
    bool lost;
    uint32_t session;
    Header clip;
    Unit *units;
    uint8_t *data;
    size_t bytes;
    IOBufferMemoryDescriptor *in[kInputs], *out[kCaptures];
    bool busy[kInputs];
    uint32_t inSize, outSize, stride, rows, captures;
    uint32_t next, at, shown, right, wrong, errors, firstWrong;
};

/* On the device's event thread, no lock of it held. */
void sink(void *context, const uint8_t *bytes, uint32_t size)
{
    Test &t = *static_cast<Test *>(context);
    Event e = {};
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
int control(Test &t, uint32_t code, void *payload, uint32_t size) {return iris_media_ioctl(IrisMediaDecoder, t.session, code, payload, size, size);}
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
    return iris_media_qbuf(IrisMediaDecoder, t.session, &b, m);
}
int load(Test &t)
{
    void *file = nullptr;
    uint64_t size = 0;
    int rc = sheng_fw_open(kClip, &file, &size);
    if (rc) return rc;
    rc = size < sizeof t.clip || size > (32u << 20) || sheng_fw_read(file, 0, &t.clip, sizeof t.clip) ? -1 : 0;
    if (!rc && (memcmp(t.clip.magic, "IRV2", 4) || !t.clip.count || t.clip.count > 4096 || t.clip.width > 4096 || t.clip.height > 4096 ||
                size < sizeof t.clip + t.clip.count * sizeof(Unit))) rc = -2;
    if (!rc) {
        t.bytes = (size_t)size - sizeof t.clip;
        t.data = static_cast<uint8_t *>(IOMallocData(t.bytes));
        if (!t.data) rc = -3;
        else if (sheng_fw_read(file, sizeof t.clip, t.data, t.bytes)) rc = -4;
    }
    sheng_fw_close(file);
    if (rc) return rc;
    t.units = reinterpret_cast<Unit *>(t.data);
    uint64_t at = t.clip.count * sizeof(Unit);
    t.at = (uint32_t)at;
    for (unsigned i = 0; i < t.clip.count; ++i) at += t.units[i].size;
    return at == t.bytes ? 0 : -5;
}
/* Every free bitstream buffer gets the next access unit; its number is the time stamp. */
int feed(Test &t)
{
    for (unsigned i = 0; i < kInputs && t.next < t.clip.count; ++i) {
        if (t.busy[i]) continue;
        const uint32_t size = t.units[t.next].size;
        if (size > t.inSize) return -1;
        memcpy(t.in[i]->getBytesNoCopy(), t.data + t.at, size);
        if (const int rc = queue(t, Output, i, size, t.inSize, t.in[i], t.next)) return rc;
        t.busy[i] = true;
        t.at += size;
        ++t.next;
    }
    return 0;
}
/* The first settings change: the pictures' layout, their buffers, and the capture port. */
int startCapture(Test &t)
{
    Format f = {};
    f.type = Capture;
    if (const int rc = control(t, GFmt, &f, sizeof f)) return rc;
    t.stride = f.planes[0].bytesperline; t.rows = f.height; t.outSize = f.planes[0].sizeimage;
    uint32_t request[5] = {8, Capture, UserPtr};
    if (const int rc = control(t, Reqbufs, request, sizeof request)) return rc;
    t.captures = request[0];
    IOLog("[video] decode: pictures %ux%u, stride %u, %u bytes, %u buffers\n", f.width, f.height, t.stride, t.outSize, t.captures);
    if (t.captures > kCaptures || t.stride < t.clip.width || t.rows < t.clip.height || t.outSize < t.stride * t.rows * 3 / 2) return -1;
    for (unsigned i = 0; i < t.captures; ++i) {
        if (!(t.out[i] = memory(t.outSize))) return -2;
        if (const int rc = queue(t, Capture, i, 0, t.outSize, t.out[i], 0)) return rc;
    }
    uint32_t type = Capture;
    return control(t, Streamon, &type, sizeof type);
}
/* The VPU wrote past the CPU's caches: the lines over the picture are dropped before it is read. */
void check(Test &t, const Buffer &b)
{
    IOBufferMemoryDescriptor *m = t.out[b.index];
    m->performOperation(kIOMemoryIncoherentIOFlush, 0, t.outSize);
    const uint8_t *luma = static_cast<const uint8_t *>(m->getBytesNoCopy()), *chroma = luma + t.stride * t.rows;
    uint32_t crc = 0;
    for (unsigned y = 0; y < t.clip.height; ++y) crc = crc32(crc, luma + y * t.stride, t.clip.width);
    for (unsigned y = 0; y < t.clip.height / 2; ++y) crc = crc32(crc, chroma + y * t.stride, t.clip.width);
    if (b.flags & FlagError) ++t.errors;
    if (t.shown < t.clip.count && crc == t.units[t.shown].crc) ++t.right;
    else {
        if (!t.wrong++) t.firstWrong = t.shown;
        if (t.wrong <= 4)
            IOLog("[video] decode: picture %u (unit %lld, flags %x, %u bytes) is %08x, not %08x; luma %02x %02x %02x %02x chroma %02x %02x\n", t.shown, b.sec,
                  b.flags, b.plane.bytesused, crc, t.shown < t.clip.count ? t.units[t.shown].crc : 0, luma[0], luma[1], luma[2], luma[3], chroma[0], chroma[1]);
    }
    ++t.shown;
}
/* 0 when the clip ended, else the step that failed. */
int decode(Test &t, int &rc)
{
    if ((rc = iris_media_open(IrisMediaDecoder, &t.session))) return 1;
    Format f = {};
    f.type = Output; f.width = t.clip.width; f.height = t.clip.height; f.pixelformat = memcmp(t.clip.codec, "hvc1", 4) ? FourccH264 : FourccHevc;
    if ((rc = control(t, SFmt, &f, sizeof f))) return 2;
    t.inSize = f.planes[0].sizeimage;
    uint32_t request[5] = {kInputs, Output, UserPtr}, type = Output;
    if ((rc = control(t, Reqbufs, request, sizeof request))) return 3;
    for (unsigned i = 0; i < kInputs; ++i) if (!(t.in[i] = memory(t.inSize))) return 4;
    if ((rc = control(t, Streamon, &type, sizeof type))) return 5;
    IOLog("[video] decode: input port on, %u byte buffers\n", t.inSize);
    if ((rc = feed(t))) return 6;
    for (bool capturing = false, draining = false;;) {
        Event e;
        if (!nextEvent(t, e, 3000)) return 7;
        if (e.session != t.session) continue;
        if (e.kind == KindError) return 8;
        if (e.kind == KindEvent) {
            if (e.value == EventEos) return 0;
            if (e.value != EventSourceChange) continue;
            if (capturing) return 9;   /* the clip has one size */
            if ((rc = startCapture(t))) return 10;
            capturing = true;
        } else if (e.buffer.type == Output) {
            if (e.buffer.index < kInputs) t.busy[e.buffer.index] = false;
            if (e.buffer.flags & FlagError) ++t.errors;
            if ((rc = feed(t))) return 11;
        } else if (e.buffer.index < t.captures) {
            if (e.buffer.plane.bytesused) check(t, e.buffer);
            else if (e.buffer.flags & FlagError) ++t.errors;
            if (!draining || t.shown < t.clip.count) (void)queue(t, Capture, e.buffer.index, 0, t.outSize, t.out[e.buffer.index], 0);
        }
        if (capturing && !draining && t.next == t.clip.count) {
            uint32_t stop[18] = {1};   /* struct v4l2_decoder_cmd: STOP */
            if ((rc = control(t, DecoderCmd, stop, sizeof stop))) return 12;
            draining = true;
        }
    }
}
}  // namespace

bool videoDecodeTest(char *summary, size_t size)
{
    static Test *test;   // kept: the device's event thread may hold its address
    if (!test) test = IOMallocType(Test);
    Test &t = *test;
    if (!t.lock) t.lock = IOLockAlloc();
    int rc = load(t);
    if (rc) {
        snprintf(summary, size, "decode: no clip (%d)", rc);
        IOLog("[video] %s\n", summary);
        return false;
    }
    IOLog("[video] decode: %.4s, %u pictures of %ux%u, %lu bytes\n", t.clip.codec, t.clip.count, t.clip.width, t.clip.height, (unsigned long)t.bytes);
    iris_media_set_sink(IrisMediaDecoder, sink, &t);
    uint64_t begin = mach_absolute_time(), ns;
    const int step = decode(t, rc);
    absolutetime_to_nanoseconds(mach_absolute_time() - begin, &ns);
    uint32_t type = Capture;
    if (t.session) {
        (void)control(t, Streamoff, &type, sizeof type);
        type = Output;
        (void)control(t, Streamoff, &type, sizeof type);
        iris_media_close(IrisMediaDecoder, t.session);
    }
    iris_media_set_sink(IrisMediaDecoder, nullptr, nullptr);
    for (auto &m : t.in) OSSafeReleaseNULL(m);
    for (auto &m : t.out) OSSafeReleaseNULL(m);
    snprintf(summary, size, "decode: step %d rc %d, %u/%u right %u wrong (first %u) err %u in %llums", step, rc, t.right, t.clip.count, t.wrong,
             t.firstWrong, t.errors, ns / 1000000);
    IOLog("[video] %s\n", summary);
    IOLog("[video] decode: device %u %u %u %u %u %x %u depth %x size %x in %u out %u pictures %u errors %u ioctl %x\n", iris_media_stats[0],
          iris_media_stats[1], iris_media_stats[2], iris_media_stats[3], iris_media_stats[4], iris_media_stats[5], iris_media_stats[6],
          iris_media_stats[7], iris_media_stats[8], iris_media_stats[9], iris_media_stats[10], iris_media_stats[11], iris_media_stats[12],
          iris_media_stats[13]);
    IOFreeData(t.data, t.bytes);
    t.data = nullptr;
    return !step && t.right == t.clip.count && !t.wrong && !t.errors;
}
