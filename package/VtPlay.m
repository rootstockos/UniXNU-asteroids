// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: decodes the test clips through VideoToolbox and compares every picture with the checksum a Mac computed for it. TESTING ONLY,
// staged by scripts/build-wifi-userspace.py when UNIXNU_VIDEO_TEST_CLIP names clips (scripts/make-video-test-clip.swift has the format).
// The result is this process's "[gpu client text]" row of the boot log: per clip the right pictures of all, whether VideoToolbox says it
// used hardware, wrong pictures and errors, and the milliseconds.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <zlib.h>

// One line of up to 63 characters in the driver's row for this process, one character per refused IOServiceOpen.
static void say(const char *format, ...) {
  static io_service_t accelerator;
  char text[64];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(text, sizeof text, format, arguments);
  va_end(arguments);
  NSLog(@"video test: %s", text);
  if (!accelerator) accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
  if (!accelerator) return;
  io_connect_t none = IO_OBJECT_NULL;
  if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477fffu, &none)) IOServiceClose(none);
  for (int i = 0; text[i]; ++i)
    if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477000u | (uint8_t)text[i], &none)) IOServiceClose(none);
}
struct Clip {char magic[4], codec[4]; uint32_t width, height, count; struct {uint32_t size, display, crc;} unit[];};
struct Result {const struct Clip *clip; _Atomic unsigned right, wrong, errors; _Atomic int status;};

static void picture(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime time, CMTime duration) {
  struct Result *r = context;
  if (status || !image) {atomic_fetch_add(&r->errors, 1); atomic_store(&r->status, status); return;}
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  uLong crc = 0;
  for (int plane = 0; plane < 2; ++plane) {
    const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
    const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
    for (uint32_t y = 0; base && y < r->clip->height >> plane; ++y) crc = crc32(crc, base + y * stride, r->clip->width);
  }
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  const int64_t n = time.value;
  if (n >= 0 && n < r->clip->count && crc == r->clip->unit[n].crc) atomic_fetch_add(&r->right, 1); else atomic_fetch_add(&r->wrong, 1);
}
// The NAL units of an access unit, each after a four-byte start code: the parameter sets to `sets`, the rest length-prefixed to `out`.
static void split(const uint8_t *p, size_t size, bool hevc, NSMutableArray<NSData *> *sets, NSMutableData *out) {
  for (size_t at = 4, end; at < size; at = end + 4) {
    for (end = at; end < size && !(end + 4 <= size && !p[end] && !p[end + 1] && !p[end + 2] && p[end + 3] == 1); ++end) {}
    const unsigned type = hevc ? p[at] >> 1 & 63 : p[at] & 31;
    if (hevc ? type >= 32 && type <= 34 : type == 7 || type == 8) {[sets addObject:[NSData dataWithBytes:p + at length:end - at]]; continue;}
    const uint32_t length = CFSwapInt32HostToBig((uint32_t)(end - at));
    [out appendBytes:&length length:4];
    [out appendBytes:p + at length:end - at];
  }
}
// "avc 60/60 hw1 w0 e0 830ms"; the step and the error when it cannot start.
static NSString *play(NSData *file) {
  const struct Clip *clip = file.bytes;
  if (file.length < sizeof *clip || memcmp(clip->magic, "IRV2", 4)) return @"no clip";
  const bool hevc = !memcmp(clip->codec, "hvc1", 4);
  NSString *name = hevc ? @"hvc" : @"avc";
  struct Result r = {.clip = clip};
  const uint8_t *unit = (const uint8_t *)&clip->unit[clip->count];
  NSMutableArray<NSData *> *sets = [NSMutableArray array];
  split(unit, clip->unit[0].size, hevc, sets, [NSMutableData data]);
  const uint8_t *pointers[8]; size_t sizes[8]; size_t count = MIN(sets.count, 8u);
  for (size_t i = 0; i < count; ++i) {pointers[i] = sets[i].bytes; sizes[i] = sets[i].length;}
  CMVideoFormatDescriptionRef format = NULL;
  OSStatus status = hevc ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, count, pointers, sizes, 4, NULL, &format)
                         : CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, count, pointers, sizes, 4, &format);
  if (status) return [NSString stringWithFormat:@"%@ format %d", name, (int)status];
  NSDictionary *pixels = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
  const VTDecompressionOutputCallbackRecord callback = {picture, &r};
  VTDecompressionSessionRef session = NULL;
  status = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)pixels, &callback, &session);
  if (status) {CFRelease(format); return [NSString stringWithFormat:@"%@ session %d", name, (int)status];}
  const CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
  for (uint32_t i = 0; i < clip->count; unit += clip->unit[i++].size) {
    @autoreleasepool {
      NSMutableData *data = [NSMutableData data];
      split(unit, clip->unit[i].size, hevc, [NSMutableArray array], data);
      CMBlockBufferRef block = NULL;
      CMSampleBufferRef sample = NULL;
      CMBlockBufferCreateWithMemoryBlock(NULL, NULL, data.length, NULL, NULL, 0, data.length, kCMBlockBufferAssureMemoryNowFlag, &block);
      CMBlockBufferReplaceDataBytes(data.bytes, block, 0, data.length);
      const CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeMake(clip->unit[i].display, 30), kCMTimeInvalid};
      const size_t size = data.length;
      CMSampleBufferCreateReady(NULL, block, format, 1, 1, &timing, 1, &size, &sample);
      status = VTDecompressionSessionDecodeFrame(session, sample, kVTDecodeFrame_EnableAsynchronousDecompression, NULL, NULL);
      if (status) {atomic_fetch_add(&r.errors, 1); atomic_store(&r.status, status);}
      CFRelease(sample);
      CFRelease(block);
    }
  }
  VTDecompressionSessionWaitForAsynchronousFrames(session);
  const int ms = (int)((CFAbsoluteTimeGetCurrent() - begin) * 1000);
  CFBooleanRef hardware = NULL;
  VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hardware);
  VTDecompressionSessionInvalidate(session);
  CFRelease(session);
  CFRelease(format);
  NSString *text = [NSString stringWithFormat:@"%@ %u/%u hw%d w%u e%u:%d %dms", name, r.right, clip->count, hardware == kCFBooleanTrue, r.wrong,
                    r.errors, r.status, ms];
  if (hardware) CFRelease(hardware);
  return text;
}
int main(void) {
  @autoreleasepool {
    sleep(25);   // the home screen first
    for (unsigned round = 1;; ++round) {
      @autoreleasepool {
        NSMutableArray<NSString *> *results = [NSMutableArray array];
        for (int i = 0; i < 4; ++i) {
          NSString *path = [NSString stringWithFormat:@"/private/var/ngpu/firmware/video-test/clip%@.bin", i ? @(i) : @""];
          NSData *file = [NSData dataWithContentsOfFile:path];
          if (!file) break;
          say("%u clip %d", round, i);
          [results addObject:play(file)];
          say("%u %s", round, results.lastObject.UTF8String);
          sleep(3);
        }
        if (!results.count) {say("no clips"); return 0;}
      }
    }
  }
}
