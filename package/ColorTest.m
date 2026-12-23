// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: draws a solid red and a solid blue picture of every likely pixel format through Core Animation (CARenderer, the renderer that
// backboardd composites with) and reports the colors that came out. TESTING ONLY, staged by scripts/build-wifi-userspace.py with
// UNIXNU_COLOR_TEST=1. The result is this process's "[gpu client text]" row of the boot log, one format at a time: "420v r=fe0000 b=0000fe".
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurfaceRef.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>
#include <AudioToolbox/AudioToolbox.h>
#include <AVFAudio/AVFAudio.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/wait.h>

enum {Side = 256};

// One line of up to 63 characters in the driver's row for this process, one character per refused IOServiceOpen (as package/VtPlay.m). The
// boot log keeps the latest line only and is saved every 2 s.
static void say(const char *format, ...) {
  static io_service_t accelerator;
  char text[64];
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(text, sizeof text, format, arguments);
  va_end(arguments);
  puts(text);
  fflush(stdout);
#if TARGET_OS_IPHONE
  if (!accelerator) accelerator = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
  if (!accelerator) return;
  io_connect_t none = IO_OBJECT_NULL;
  if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477fffu, &none)) IOServiceClose(none);
  for (int i = 0; text[i]; ++i)
    if (!IOServiceOpen(accelerator, mach_task_self(), 0x41477000u | (uint8_t)text[i], &none)) IOServiceClose(none);
  usleep(2200000);
#else
  (void)accelerator;
#endif
}

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

// The middle pixel of `contents` drawn by Core Animation, as rrggbb; -1 when nothing could be drawn.
static int drawn(id contents) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:Side height:Side mipmapped:NO];
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> target = [device newTextureWithDescriptor:d];
  id<MTLBuffer> bytes = [device newBufferWithLength:Side * Side * 4 options:MTLResourceStorageModeShared];
  if (!target || !bytes) return -1;
  CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: queue}];
  CALayer *layer = [CALayer layer];
  layer.frame = CGRectMake(0, 0, Side, Side);
  layer.contents = contents;
  renderer.layer = layer;
  renderer.bounds = layer.frame;
  [CATransaction flush];
  [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
  [renderer addUpdateRect:layer.frame];
  [renderer render];
  [renderer endFrame];
  id<MTLCommandBuffer> commands = [queue commandBuffer];
  id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
  [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(Side, Side, 1)
               toBuffer:bytes destinationOffset:0 destinationBytesPerRow:Side * 4 destinationBytesPerImage:Side * Side * 4];
  [blit endEncoding];
  [commands commit];
  [commands waitUntilCompleted];
  const uint8_t *p = (const uint8_t *)bytes.contents + (Side / 2 * Side + Side / 2) * 4;
  return p[2] << 16 | p[1] << 8 | p[0];
}

// A solid picture: `unit` bytes repeat along every row of each plane.
struct Plane {uint8_t size, unit[8];};
struct Format {const char *name; OSType type; struct Plane red[2], blue[2];};
// Y'CbCr of BT.709: red (Y 63, Cb 102, Cr 240), blue (32, 240, 118) in video range; full range red (54, 99, 255), blue (18, 255, 116).
static const struct Format formats[] = {
  {"420v", '420v', {{1, {63}}, {2, {102, 240}}}, {{1, {32}}, {2, {240, 118}}}},
  {"420f", '420f', {{1, {54}}, {2, {99, 255}}}, {{1, {18}}, {2, {255, 116}}}},
  {"422v", '422v', {{1, {63}}, {2, {102, 240}}}, {{1, {32}}, {2, {240, 118}}}},
  {"2vuy", '2vuy', {{4, {102, 63, 240, 63}}}, {{4, {240, 32, 118, 32}}}},
  {"yuvs", 'yuvs', {{4, {63, 102, 63, 240}}}, {{4, {32, 240, 32, 118}}}},
  {"yuvf", 'yuvf', {{4, {54, 99, 54, 255}}}, {{4, {18, 255, 18, 116}}}},
  {"x420", 'x420', {{2, {0x00, 63}}, {4, {0x00, 102, 0x00, 240}}}, {{2, {0x00, 32}}, {4, {0x00, 240, 0x00, 118}}}},
  {"BGRA", 'BGRA', {{4, {0, 0, 255, 255}}}, {{4, {255, 0, 0, 255}}}},
  {"RGBA", 'RGBA', {{4, {255, 0, 0, 255}}}, {{4, {0, 0, 255, 255}}}},
  {"ARGB", 32, {{4, {255, 255, 0, 0}}}, {{4, {255, 0, 0, 255}}}},
  {"L565", 'L565', {{2, {0x00, 0xf8}}}, {{2, {0x1f, 0x00}}}},
  {"L555", 'L555', {{2, {0x00, 0x7c}}}, {{2, {0x1f, 0x00}}}},
  {"l10r", 'l10r', {{4, {0x00, 0x00, 0xf0, 0xff}}}, {{4, {0xff, 0x03, 0x00, 0xc0}}}},
};

static CVPixelBufferRef picture(const struct Format *f, const struct Plane planes[2]) {
  CVPixelBufferRef buffer = NULL;
  if (CVPixelBufferCreate(NULL, Side, Side, f->type, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &buffer)) return NULL;
  CVBufferSetAttachment(buffer, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
  CVPixelBufferLockBaseAddress(buffer, 0);
  const size_t count = MAX(CVPixelBufferGetPlaneCount(buffer), 1);
  for (size_t plane = 0; plane < count && plane < 2; ++plane) {
    const bool planar = CVPixelBufferIsPlanar(buffer);
    uint8_t *base = planar ? CVPixelBufferGetBaseAddressOfPlane(buffer, plane) : CVPixelBufferGetBaseAddress(buffer);
    const size_t row = planar ? CVPixelBufferGetBytesPerRowOfPlane(buffer, plane) : CVPixelBufferGetBytesPerRow(buffer);
    const size_t rows = planar ? CVPixelBufferGetHeightOfPlane(buffer, plane) : Side;
    for (size_t i = 0; base && planes[plane].size && i < row * rows; ++i) base[i] = planes[plane].unit[i % row % planes[plane].size];
  }
  CVPixelBufferUnlockBaseAddress(buffer, 0);
  return buffer;
}

// The same as a bare surface, for the packed formats CoreVideo makes no buffer of.
static IOSurfaceRef surface(const struct Format *f, const struct Plane *plane) CF_RETURNS_RETAINED {
  IOSurfaceRef made = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @(Side), (id)kIOSurfaceHeight: @(Side),
    (id)kIOSurfaceBytesPerElement: @(plane->size), (id)kIOSurfaceBytesPerRow: @(Side * plane->size), (id)kIOSurfacePixelFormat: @(f->type)});
  if (!made) return NULL;
  IOSurfaceLock(made, 0, NULL);
  uint8_t *base = IOSurfaceGetBaseAddress(made);
  for (size_t i = 0; i < Side * Side * plane->size; ++i) base[i] = plane->unit[i % plane->size];
  IOSurfaceUnlock(made, 0, NULL);
  return made;
}

// `buffer` converted to BGRA by VideoToolbox, the middle pixel as rrggbb.
static int transferred(CVPixelBufferRef buffer) {
  VTPixelTransferSessionRef session = NULL;
  CVPixelBufferRef out = NULL;
  int color = -1;
  if (!VTPixelTransferSessionCreate(NULL, &session) &&
      !CVPixelBufferCreate(NULL, Side, Side, 'BGRA', (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &out) &&
      !VTPixelTransferSessionTransferImage(session, buffer, out)) {
    CVPixelBufferLockBaseAddress(out, kCVPixelBufferLock_ReadOnly);
    const uint8_t *p = (const uint8_t *)CVPixelBufferGetBaseAddress(out) + Side / 2 * CVPixelBufferGetBytesPerRow(out) + Side / 2 * 4;
    color = p[2] << 16 | p[1] << 8 | p[0];
    CVPixelBufferUnlockBaseAddress(out, kCVPixelBufferLock_ReadOnly);
  }
  if (session) CFRelease(session);
  if (out) CFRelease(out);
  return color;
}

// A solid picture written as `type` and read back as a thumbnail, as Photos and web pages do.
static CGImageRef file(CFStringRef type, bool blue) CF_RETURNS_RETAINED {
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef context = CGBitmapContextCreate(NULL, 512, 512, 8, 0, space, (uint32_t)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
  CGContextSetRGBFillColor(context, !blue, 0, blue, 1);
  CGContextFillRect(context, CGRectMake(0, 0, 512, 512));
  CGImageRef source = CGBitmapContextCreateImage(context);
  NSMutableData *data = [NSMutableData data];
  CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)data, type, 1, NULL);
  CGImageRef image = NULL;
  if (destination) {
    CGImageDestinationAddImage(destination, source, NULL);
    if (CGImageDestinationFinalize(destination)) {
      CGImageSourceRef reader = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
      if (reader) {
        image = CGImageSourceCreateThumbnailAtIndex(reader, 0, (__bridge CFDictionaryRef)@{
          (id)kCGImageSourceCreateThumbnailFromImageAlways: @YES, (id)kCGImageSourceThumbnailMaxPixelSize: @(Side),
          (id)kCGImageSourceShouldCacheImmediately: @YES});
        CFRelease(reader);
      }
    }
    CFRelease(destination);
  }
  CGImageRelease(source);
  CGContextRelease(context);
  CGColorSpaceRelease(space);
  return image;
}

// Silence through an IO buffer of 4096 frames, Safari's: does the queue start, and does its clock run?
static void silence(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer) {AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);}
static void sound(void) {
  NSError *error = nil;
  double io = 0;
#if TARGET_OS_IPHONE
  AVAudioSession *session = AVAudioSession.sharedInstance;
  [session setCategory:AVAudioSessionCategoryPlayback error:&error];
  [session setPreferredIOBufferDuration:4096 / 48000.0 error:&error];
  [session setActive:YES error:&error];
  io = session.IOBufferDuration;
#endif
  const AudioStreamBasicDescription format = {48000, kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 4, 1, 4, 2, 16, 0};
  AudioQueueRef queue = NULL;
  OSStatus made = AudioQueueNewOutput(&format, silence, NULL, NULL, NULL, 0, &queue), started = -1, timed = -1;
  AudioTimeStamp now = {0};
  for (int i = 0; queue && i < 3; ++i) {
    AudioQueueBufferRef buffer;
    if (AudioQueueAllocateBuffer(queue, 48000, &buffer)) break;
    memset(buffer->mAudioData, 0, 48000);
    buffer->mAudioDataByteSize = 48000;
    silence(NULL, queue, buffer);
  }
  if (queue) started = AudioQueueStart(queue, NULL);
  if (!started) {sleep(2); timed = AudioQueueGetCurrentTime(queue, NULL, &now, NULL);}
  say("sound io=%.1fms err=%ld made=%d start=%d time=%d frames=%.0f", io * 1000, (long)error.code, (int)made, (int)started, (int)timed, now.mSampleTime);
}

enum {Formats = sizeof formats / sizeof *formats, Files = 3, Sound = 2 * Formats + Files, Steps};
// Step n: the formats drawn by Core Animation, then the image files, then the formats converted by VideoToolbox.
static void step(int n) {
  if (n == Sound) {sound(); return;}
  if (n >= Formats && n < Formats + Files) {
    NSString *type = @[@"public.jpeg", @"public.png", @"public.heic"][n - Formats];
    const char *name = type.UTF8String + 7;
    CGImageRef r = file((__bridge CFStringRef)type, false), b = file((__bridge CFStringRef)type, true);
    if (!r || !b) {say("%s no image", name); return;}
    say("%s info=%x bpp=%zu r=%06x b=%06x", name, (unsigned)CGImageGetBitmapInfo(r), CGImageGetBitsPerPixel(r), drawn((__bridge id)r), drawn((__bridge id)b));
    return;
  }
  const bool convert = n >= Formats;
  const struct Format *f = formats + (convert ? n - Formats - Files : n);
  CVPixelBufferRef r = picture(f, f->red), b = picture(f, f->blue);
  if ((!r || !b) && !convert) {
    IOSurfaceRef red = surface(f, f->red), blue = surface(f, f->blue);
    if (red && blue) say("%s ca (surface) r=%06x b=%06x", f->name, drawn((__bridge id)red), drawn((__bridge id)blue));
    else say("%s no surface", f->name);
    return;
  }
  if (!r || !b) {say("%s no buffer", f->name); return;}
  if (convert) say("%s vt r=%06x b=%06x", f->name, transferred(r), transferred(b));
  else say("%s ca r=%06x b=%06x", f->name, drawn((__bridge id)CVPixelBufferGetIOSurface(r)), drawn((__bridge id)CVPixelBufferGetIOSurface(b)));
}

// Every step in its own process, so that one that crashes or hangs costs its own line only.
int main(int argc, char **argv) {
  if (argc > 1) @autoreleasepool {
    alarm(12);
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    if (!queue) {say("no Metal"); return 1;}
    step(atoi(argv[1]));
    return 0;
  }
#if TARGET_OS_IPHONE
  sleep(20);
#endif
  // The sound first: it is one line.
  for (int i = 0; i < Steps; ++i) {
    const int n = i ? i - 1 : Sound;
    char number[8];
    snprintf(number, sizeof number, "%d", n);
    extern char **environ;
    pid_t child;
    int status = 0;
    if (posix_spawn(&child, argv[0], NULL, NULL, (char *[]){argv[0], number, NULL}, environ)) {say("no process"); break;}
    waitpid(child, &status, 0);
    if (status) say("step %d status %x", n, status);
  }
  say("done");
  return 0;
}
