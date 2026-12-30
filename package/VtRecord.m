// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: codes drawn, moving pictures through VideoToolbox as a video recording does, decodes them again and compares. TESTING ONLY, staged by
// scripts/build-wifi-userspace.py with UNIXNU_VIDEO_RECORD_TEST=1; wants video=5. The result is this process's "[gpu client text]"
// row of the boot log, two lines a run: "hvc 1920x1080 150/150 hw1 41.3dB low 39.8 fine 97%", then "5.0s 7.9Mbit keys 5 late 12/31ms e0:0".
// On a Mac: clang -fobjc-arc -framework Foundation -framework IOKit -framework VideoToolbox -framework CoreMedia -framework CoreVideo VtRecord.m
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#include <TargetConditionals.h>
#include <unistd.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>

enum { Most = 900, Rate = 30, Waiting = 6 };   // Waiting: pictures at the encoder at most, as a camera has only a few

// One line of up to 63 characters in the driver's row for this process, one character per refused IOServiceOpen (as VtPlay.m).
static void say(const char *format, ...) {
  static io_service_t accelerator;
  char text[64];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(text, sizeof text, format, arguments);
  va_end(arguments);
  NSLog(@"record test: %s", text);
#if TARGET_OS_IPHONE
  static CFAbsoluteTime last;   // the boot log reads the row every two seconds
  const double wait = last + 2.5 - CFAbsoluteTimeGetCurrent();
  if (wait > 0) usleep((useconds_t)(wait * 1e6));
  last = CFAbsoluteTimeGetCurrent();
  if (!accelerator) accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
  if (!accelerator) return;
  io_connect_t none = IO_OBJECT_NULL;
  if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477fffu, &none)) IOServiceClose(none);
  for (int i = 0; text[i]; ++i)
    if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477000u | (uint8_t)text[i], &none)) IOServiceClose(none);
#else
  (void)accelerator;
#endif
}

// Picture n: slow waves that move, a hard-edged square that moves faster, colours that change with the place, and below them a field of upright
// lines two pixels wide that moves too: an encoder that makes its pictures smooth first loses those, and nothing else here shows it.
static uint8_t wave[1024];
static void line(uint8_t *to, size_t width, size_t y, size_t height, int n, bool colour) {
  const size_t side = height / 6, left = (size_t)(n * 9) % (width - side), top = height / 3 + (size_t)(n * 2) % side;
  const size_t scale = colour ? 2 : 1, row = y * scale;
  if (!colour) for (size_t x = 0; x < width; ++x) to[x] = (uint8_t)(48 + (wave[(x + (size_t)n * 3) & 1023] + wave[(row * 2 + x / 2) & 1023]) / 2);
  else for (size_t x = 0; x < width; x += 2) to[x] = wave[(x + row) & 1023], to[x + 1] = wave[(row * 2 + (size_t)n * 2) & 1023];
  if (row >= top && row < top + side) for (size_t x = left & ~(size_t)1; x < left + side; ++x) to[x] = colour ? (x & 1 ? 90 : 150) : (x / 8 + row / 8) & 1 ? 220 : 30;
  if (!colour && y >= height / 4 * 3 && y < height / 8 * 7) for (size_t x = width / 4; x < width / 2; ++x) to[x] = (x + (size_t)n) & 2 ? 160 : 100;
}
static void draw(CVPixelBufferRef b, int n) {
  CVPixelBufferLockBaseAddress(b, 0);
  const size_t width = CVPixelBufferGetWidth(b), height = CVPixelBufferGetHeight(b);
  for (size_t plane = 0; plane < 2; ++plane) {
    uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, plane);
    for (size_t y = 0; y < height >> plane; ++y) line(base + y * CVPixelBufferGetBytesPerRowOfPlane(b, plane), width, y, height, n, plane);
  }
  CVPixelBufferUnlockBaseAddress(b, 0);
}
// How far a decoded picture is from the one drawn, in dB: 40 looks the same, 30 is visibly worse.
static double likeness(CVPixelBufferRef b, int n) {
  CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  const size_t width = CVPixelBufferGetWidth(b), height = CVPixelBufferGetHeight(b);
  uint8_t *want = malloc(width);
  uint64_t sum = 0;
  for (size_t plane = 0; plane < 2; ++plane) {
    const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, plane);
    for (size_t y = 0; y < height >> plane; ++y) {
      const uint8_t *is = base + y * CVPixelBufferGetBytesPerRowOfPlane(b, plane);
      uint32_t row = 0;
      line(want, width, y, height, n, plane);
      for (size_t x = 0; x < width; ++x) { const int d = is[x] - want[x]; row += (uint32_t)(d * d); }
      sum += row;
    }
  }
  free(want);
  CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  return sum ? 10 * log10(255. * 255. * (double)(width * height * 3 / 2) / (double)sum) : 99;
}

// How much of the fine lines' contrast is left, in percent.
static double fineness(CVPixelBufferRef b) {
  CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  const size_t width = CVPixelBufferGetWidth(b), height = CVPixelBufferGetHeight(b), from = height / 4 * 3 + 16, to = height / 8 * 7 - 16;
  uint64_t sum = 0, count = 0;
  for (size_t y = from; y < to; ++y) {
    const uint8_t *is = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, 0) + y * CVPixelBufferGetBytesPerRowOfPlane(b, 0);
    for (size_t x = width / 4 + 16; x < width / 2 - 16; ++x, ++count) sum += (uint64_t)abs(is[x] - is[x + 2]);
  }
  CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
  return (double)sum / (double)count / 60 * 100;
}

typedef struct {
  _Atomic int coded, right, errors, status, keys, longest, total;
  _Atomic long bytes;
  CFAbsoluteTime given[Most];
  double all, low, fine;         // dB, dB, percent; the decoder's callback only
  void *samples;                 // NSMutableArray, under @synchronized
  void *room;                    // dispatch_semaphore_t: one for each picture the encoder may hold
} Run;
static void failed(Run *r, OSStatus status) { atomic_fetch_add(&r->errors, 1); atomic_store(&r->status, status); }

static void coded(void *context, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
  Run *r = context;
  const int n = (int)(intptr_t)frame;
  dispatch_semaphore_signal((__bridge dispatch_semaphore_t)r->room);
  if (status || !sample) { failed(r, status ? status : -1); return; }
  const int took = (int)((CFAbsoluteTimeGetCurrent() - r->given[n]) * 1000);
  atomic_fetch_add(&r->total, took);
  if (took > r->longest) r->longest = took;
  atomic_fetch_add(&r->bytes, (long)CMSampleBufferGetTotalSampleSize(sample));
  CFArrayRef about = CMSampleBufferGetSampleAttachmentsArray(sample, false);
  CFBooleanRef needs = about && CFArrayGetCount(about) ? CFDictionaryGetValue(CFArrayGetValueAtIndex(about, 0), kCMSampleAttachmentKey_NotSync) : NULL;
  if (needs != kCFBooleanTrue) atomic_fetch_add(&r->keys, 1);
  atomic_fetch_add(&r->coded, 1);
  NSMutableArray *samples = (__bridge NSMutableArray *)r->samples;
  @synchronized (samples) { [samples addObject:(__bridge id)sample]; }
}
static void decoded(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime time, CMTime duration) {
  Run *r = context;
  if (status || !image) { failed(r, status ? status : -2); return; }
  const double is = likeness(image, (int)time.value);
  r->all += is, r->fine += fineness(image);
  if (is < r->low) r->low = is;
  if (is > 28) atomic_fetch_add(&r->right, 1);
}

static void run(CMVideoCodecType codec, int width, int height, int bitrate, int frames) {
  const char *name = codec == kCMVideoCodecType_HEVC ? "hvc" : "avc";
  Run *r = calloc(1, sizeof *r);
  NSMutableArray *samples = [NSMutableArray array];
  dispatch_semaphore_t room = dispatch_semaphore_create(0);
  for (int i = 0; i < Waiting; ++i) dispatch_semaphore_signal(room);
  r->samples = (__bridge void *)samples, r->room = (__bridge void *)room, r->low = 99;
  say("%s %dx%d starts", name, width, height);
  NSDictionary *pixels = @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferWidthKey: @(width),
                            (id)kCVPixelBufferHeightKey: @(height), (id)kCVPixelBufferIOSurfacePropertiesKey: @{} };
  CVPixelBufferPoolRef pool = NULL;
  CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)pixels, &pool);
  VTCompressionSessionRef session = NULL;
  OSStatus status = VTCompressionSessionCreate(NULL, width, height, codec, (__bridge CFDictionaryRef)@{ @"RequireHardwareAcceleratedVideoEncoder": @YES },
                                               (__bridge CFDictionaryRef)pixels, NULL, coded, r, &session);
  if (status) { say("%s %dx%d: no encoder %d", name, width, height, (int)status); CVPixelBufferPoolRelease(pool); free(r); return; }
  VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
  VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
  VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(Rate));
  VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(Rate));
  VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(bitrate));
  VTCompressionSessionPrepareToEncodeFrames(session);
  const CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
  for (int n = 0; n < frames; ++n) @autoreleasepool {
    CVPixelBufferRef b = NULL;
    if (dispatch_semaphore_wait(room, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC))) { failed(r, -3); break; }
    if ((status = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &b))) { failed(r, status); continue; }
    draw(b, n);
    const double wait = begin + (double)n / Rate - CFAbsoluteTimeGetCurrent();   // as the camera gives them
    if (wait > 0) usleep((useconds_t)(wait * 1e6));
    r->given[n] = CFAbsoluteTimeGetCurrent();
    if ((status = VTCompressionSessionEncodeFrame(session, b, CMTimeMake(n, Rate), CMTimeMake(1, Rate), NULL, (void *)(intptr_t)n, NULL))) failed(r, status);
    CVPixelBufferRelease(b);
  }
  if ((status = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid))) failed(r, status);
  const double seconds = CFAbsoluteTimeGetCurrent() - begin;
  CFBooleanRef hardware = NULL;
  VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hardware);
  VTCompressionSessionInvalidate(session);
  CFRelease(session);
  VTDecompressionSessionRef decoder = NULL;
  const VTDecompressionOutputCallbackRecord callback = { decoded, r };
  CMFormatDescriptionRef format = NULL;
  for (id one in samples) {
    CMSampleBufferRef sample = (__bridge CMSampleBufferRef)one;
    CMFormatDescriptionRef its = CMSampleBufferGetFormatDescription(sample);
    if (!decoder || !CMFormatDescriptionEqual(its, format)) {
      if (decoder) { VTDecompressionSessionWaitForAsynchronousFrames(decoder); VTDecompressionSessionInvalidate(decoder); CFRelease(decoder); decoder = NULL; }
      format = its;
      if ((status = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)pixels, &callback, &decoder))) { failed(r, status); break; }
    }
    if ((status = VTDecompressionSessionDecodeFrame(decoder, sample, kVTDecodeFrame_EnableAsynchronousDecompression, NULL, NULL))) failed(r, status);
  }
  if (decoder) { VTDecompressionSessionWaitForAsynchronousFrames(decoder); VTDecompressionSessionInvalidate(decoder); CFRelease(decoder); }
  say("%s %dx%d %d/%d hw%d %.1fdB low %.1f fine %.0f%%", name, width, height, r->right, frames, hardware == kCFBooleanTrue, r->coded ? r->all / r->coded : 0, r->low, r->coded ? r->fine / r->coded : 0);
  say("%.1fs %.1fMbit keys %d late %d/%dms e%d:%d", seconds, (double)r->bytes * 8 / 1e6 / ((double)frames / Rate), r->keys,
      r->coded ? r->total / r->coded : 0, r->longest, r->errors, r->status);
  if (hardware) CFRelease(hardware);
  CVPixelBufferPoolRelease(pool);
  free(r);
}

int main(void) {
  for (int i = 0; i < 1024; ++i) wave[i] = (uint8_t)(128 + 60 * sin(i * 2 * M_PI / 1024 * 3) + 20 * sin(i * 2 * M_PI / 1024 * 17));
#if TARGET_OS_IPHONE
  sleep(25);   // the home screen first
  // iOS ends a background job at a few tens of megabytes, and the pictures alone are more. 6: MEMORYSTATUS_CMD_SET_JETSAM_TASK_LIMIT.
  extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t size);
  say("room for 700 MB: %d", memorystatus_control(6, getpid(), 700, NULL, 0));
#endif
  @autoreleasepool { run(kCMVideoCodecType_HEVC, 1920, 1080, 8000000, 90); }
  @autoreleasepool { run(kCMVideoCodecType_H264, 1920, 1080, 10000000, 90); }
  @autoreleasepool { run(kCMVideoCodecType_HEVC, 1920, 1440, 10000000, 90); }   // a recording from Photo mode is 4:3
  @autoreleasepool { run(kCMVideoCodecType_HEVC, 3840, 2160, 24000000, 90); }
  @autoreleasepool { run(kCMVideoCodecType_HEVC, 1920, 1080, 8000000, 900); }
  say("done");
}
