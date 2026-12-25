/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraPlugIn.m on the Mac: the real CoreMedia makes the objects, this file is the kernel's service and CMCapture. */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <dlfcn.h>
#include "CameraPicture.h"
#include "CameraService.h"
#include "CameraPlugIn.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

/* --- the service --- */
enum { STEP = 0x24c000 };
static uint8_t *frames;
static _Atomic uint64_t number_, exposure_ = 32000, starts, stops, quiet, exposed;
static _Atomic bool on;
#undef IOServiceGetMatchingService
static void fill(uint8_t *f, int level) {
    for (int y = 0; y < 1200; y++) for (int x = 0; x < 400; x++) { uint8_t *p = f + y * 2000 + x * 5; p[0] = p[1] = p[2] = p[3] = (uint8_t)(16 + level), p[4] = 0; }
}
io_service_t test_get(mach_port_t m, CFDictionaryRef d) { (void)m; CFRelease(d); return 77; }
kern_return_t test_open(io_service_t s, task_port_t t, uint32_t k, io_connect_t *c) { (void)s; (void)t; (void)k; *c = 78; return 0; }
kern_return_t test_release(io_object_t o) { (void)o; return 0; }
kern_return_t test_close(io_connect_t c) { (void)c; return 0; }
kern_return_t test_map(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *a, mach_vm_size_t *s, IOOptionBits o) {
    (void)c; (void)type; (void)t; (void)o; frames = calloc(3, STEP); for (int i = 0; i < 3; i++) fill(frames + i * STEP, 60);
    *a = (mach_vm_address_t)frames; *s = 3 * STEP; return 0;
}
kern_return_t test_struct(mach_port_t c, uint32_t sel, const void *in, size_t n, void *out, size_t *m) {
    (void)c; (void)out; (void)m; CHECK(sel == AppleCameraLog && n <= ASTEROIDS_CAMERA_LOG_LINE, "log of %zu", n);
    if (getenv("VERBOSE")) printf("[camera-log] %.*s\n", (int)n, (const char *)in);
    return 0;
}
kern_return_t test_scalar(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t n, uint64_t *out, uint32_t *m) {
    (void)c;
    switch (sel) {
    case AppleCameraStart: CHECK(!on, "started twice"); on = true, starts++; out[0] = 1600, out[1] = 1200, out[2] = 2000, out[3] = STEP; return 0;
    case AppleCameraStop: CHECK(on, "stopped twice"); on = false, stops++; return 0;
    case AppleCameraExpose: CHECK(n == 1 && in[0] >= PICTURE_EXPOSURE_MIN && in[0] <= PICTURE_EXPOSURE_MAX, "exposure %llu", in[0]); exposure_ = in[0]; exposed++; return 0;
    case AppleCameraNext:
        CHECK(n == 2 && *m == 4 && on, "next %u %u", n, *m);
        if (quiet) { quiet--; usleep(20000); return quiet % 2 ? kIOReturnTimeout : kIOReturnError; }
        usleep(8000);
        number_++; out[0] = number_ % 3, out[1] = number_, out[2] = mach_absolute_time(), out[3] = exposure_; return 0;
    }
    CHECK(0, "selector %u", sel); return kIOReturnBadArgument;
}

/* --- CMCapture's side: the tables as the plug-in lays them out --- */
typedef struct { uint64_t version; size_t size; void *r; void (*invalidate)(CFTypeRef), (*finalize)(CFTypeRef); CFStringRef (*describe)(CFTypeRef);
                 OSStatus (*copy)(CFTypeRef, CFStringRef, CFAllocatorRef, void *), (*set)(CFTypeRef, CFStringRef, CFTypeRef); } Base;
typedef struct { uint64_t version; OSStatus (*start)(CFTypeRef), (*stop)(CFTypeRef), (*attach)(CFTypeRef, CMSampleBufferRef, CFDictionaryRef), (*prepare)(CFTypeRef); } Stream;
typedef struct { uint64_t version; const Base *base; const Stream *stream; } Table;
extern OSStatus ISPCaptureDeviceCreate(CFAllocatorRef, CFDictionaryRef, CFTypeRef *);
static const Table *(*table_of)(CFTypeRef);
static id get(CFTypeRef o, NSString *k, OSStatus want) {
    CFTypeRef v = NULL; OSStatus rc = table_of(o)->base->copy(o, (__bridge CFStringRef)k, NULL, &v);
    CHECK(rc == want, "%s: %d", k.UTF8String, rc); return CFBridgingRelease(v);
}
static void set(CFTypeRef o, NSString *k, id v) { CHECK(!table_of(o)->base->set(o, (__bridge CFStringRef)k, (__bridge CFTypeRef)v), "%s", k.UTF8String); }

/* csu_resolveFormatIndexForNamedStreamFormat of 24A446, as its instructions compare. */
static int find(NSDictionary *f, NSArray *entries) {
    int found = -1, i = 0;
    bool binned = [f[@"Binned"] boolValue], sifr = [f[@"SIFREnabled"] boolValue], fes = [f[@"FES"] boolValue];
    for (NSDictionary *e in entries) {
        int w = [e[@"FrontEndScalerOutputWidth"] intValue], h = [e[@"FrontEndScalerOutputHeight"] intValue], rate = [f[@"MaxFrameRate"] intValue];
        bool same = [f[@"SensorWidth"] intValue] == [e[@"SensorWidth"] intValue] && [f[@"SensorHeight"] intValue] == [e[@"SensorHeight"] intValue] &&
            binned == [e[@"VideoIsBinned"] boolValue] && fes == (w > 0 && h > 0) && ![e[@"SensorHDRMode"] intValue] && ![e[@"QuadraBinningFactor"] intValue] &&
            ![e[@"SensorSigningEnabled"] boolValue] && ![e[@"OptimizedForMidFrameSynchronization"] boolValue] && ![e[@"Experimental"] boolValue] &&
            sifr == [e[@"SIFREnabled"] boolValue] && (rate < 1 || rate == [e[@"VideoMaxFrameRate"] intValue]);
        if (same && fes && [f[@"FESWidth"] intValue] >= 1 && [f[@"FESHeight"] intValue] >= 1) same = w == [f[@"FESWidth"] intValue] && h == [f[@"FESHeight"] intValue];
        if (same && sifr) same = ([f[@"SIFRBinningFactor"] intValue] ?: binned ? 2 : 1) == MAX([e[@"SIFRBinningFactor"] intValue], 1);
        if (same && found < 0) found = i;
        i++;
    }
    return found;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 3, "usage: camera_plugin formats.plist"); (void)argv;
        table_of = (const Table *(*)(CFTypeRef))dlsym(RTLD_DEFAULT, "CMBaseObjectGetVTable");
        CFTypeRef device = NULL;
        OSStatus rc = ISPCaptureDeviceCreate(NULL, NULL, &device);
        CHECK(!rc && device && table_of, "create %d", rc);
        if (rc || !table_of) return 1;
        NSArray *streams = get(device, @"StreamArray", 0);
        CHECK(streams.count == 3, "%lu cameras", (unsigned long)streams.count);
        NSDictionary *names = [NSDictionary dictionaryWithContentsOfFile:@(argv[1])];
        __block int matched = 0;
        for (id s in streams) {
            CFTypeRef o = (__bridge CFTypeRef)s;
            NSDictionary *known = get(o, @"SupportedPropertiesDictionary", 0);
            for (NSString *k in known) (void)get(o, k, 0);
            (void)get(o, @"NoSuchThing", -12782);
            NSArray *entries = get(o, @"SupportedFormatsArray", 0);
            NSString *port = get(o, @"PortType", 0);
            CHECK([names[port] count], "no names for %s", port.UTF8String);
            [names[port] enumerateKeysAndObjectsUsingBlock:^(NSString *name, NSDictionary *f, BOOL *stop) { (void)stop;
                int i = find(f, entries); CHECK(i >= 0, "%s %s is not offered", port.UTF8String, name.UTF8String); matched += i >= 0; }];
            for (NSUInteger i = 0; i < entries.count; i++) {
                set(o, @"FormatIndex", @(i));
                NSDictionary *r = get(o, @"GeometricDistortionCorrectedRects", 0)[@"PrimaryScaler"];
                CHECK([r[@"Width"] doubleValue] == [entries[i][@"SupportedOutputs"][@"PrimaryScaler"][@"NativeWidth"] doubleValue], "rectangle of %lu", (unsigned long)i);
            }
            set(o, @"FormatIndex", @0);
            CHECK([get(o, @"VideoOutputConfigurations", 0)[@"Metadata"][@"SkyMaskConfiguration"][@"Width"] intValue] == 256, "defaults");
        }
        /* A preview from two cameras at a time, a pool each. */
        static _Atomic int seen[3], wrong; static double level; static CMTime before[3];
        static const uint32_t formats[] = { PICTURE_420F, PICTURE_420V, PICTURE_BGRA };
        NSMutableArray *pools = [NSMutableArray array];
        for (int i = 0; i < 3; i++) {
            CFTypeRef o = (__bridge CFTypeRef)streams[(NSUInteger)i];
            CVPixelBufferPoolRef pool = NULL;
            CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)@{ (__bridge id)kCVPixelBufferWidthKey: @1440, (__bridge id)kCVPixelBufferHeightKey: @1080,
                (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(formats[i]), (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &pool);
            [pools addObject:(__bridge id)pool]; CFRelease(pool);
            NSDictionary *first = @{ @"PrimaryScaler": @{ @"Width": @1440, @"Height": @1080, @"PixelFormat": @(formats[i]) } };
            set(o, @"VideoOutputConfigurations", first);
            if (i) set(o, @"VideoOutputConfigurations", @{ @"PrimaryScaler": @{ @"BufferPool": pools[(NSUInteger)i] } });
            else set(o, @"BufferPoolsByOutput", @{ @"PrimaryScaler": pools[0] });
            set(o, @"VideoOutputsEnabled", @{ @"PrimaryScaler": @YES, @"SecondaryScaler": @NO });
            void (^take)(CVPixelBufferRef, CMTime) = ^(CVPixelBufferRef b, CMTime t) {
                NSMutableDictionary *m = CFBridgingRelease(CVBufferCopyAttachment(b, CFSTR("MetadataDictionary"), NULL));
                if (!m || CVPixelBufferGetWidth(b) != 1440 || [m[@"ValidBufferRect"][@"Height"] intValue] != 1080 || !CVBufferCopyAttachments(b, kCVAttachmentMode_ShouldPropagate)) wrong++;
                if (CMTIME_IS_VALID(before[i]) && CMTimeCompare(t, before[i]) <= 0) wrong++;
                before[i] = t;
                if (!i) { CVPixelBufferLockBaseAddress(b, 1); level = *(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, 0); CVPixelBufferUnlockBaseAddress(b, 1); }
                seen[i]++;
            };
            void (^sample)(CMSampleBufferRef) = ^(CMSampleBufferRef b) { if (!CMGetAttachment(b, CFSTR("MetadataDictionary"), NULL)) wrong++; take(CMSampleBufferGetImageBuffer(b), CMSampleBufferGetPresentationTimeStamp(b)); };
            set(o, @"VideoOutputHandlers", @{ @"PrimaryScaler": i == 1 ? @{ @"SampleBufferHandler": sample } : @{ @"PixelBufferHandler": take } });
        }
        CFTypeRef a = (__bridge CFTypeRef)streams[0], b = (__bridge CFTypeRef)streams[1], front = (__bridge CFTypeRef)streams[2];
#define RUN(o, w) CHECK(!table_of(o)->stream->w(o), #w)
        CHECK(!table_of(a)->stream->prepare(a), "prepare");
        RUN(a, start); RUN(b, start); RUN(a, start); usleep(500000);
        CHECK(seen[0] > 5 && seen[1] > 5 && !seen[2] && !wrong, "frames %d %d %d, wrong %d", seen[0], seen[1], seen[2], wrong);
        CHECK(level > 20 && exposed, "level %.0f, exposed %llu", level, exposed);
        /* A still during the preview: through the queue, there is no handler for it. */
        CMBufferQueueRef queue = NULL; CMBufferQueueCreate(NULL, 4, CMBufferQueueGetCallbacksForUnsortedSampleBuffers(), &queue);
        set(a, @"StillImageBufferQueue", (__bridge id)queue);
        set(a, @"VideoOutputConfigurations", @{ @"StillImage": @{ @"Width": @4032, @"Height": @3024, @"PixelFormat": @(PICTURE_420F) } });
        set(a, @"StillImageCaptureNow", @{ @"SettingsID": @41 }); usleep(400000);
        CMSampleBufferRef still = (CMSampleBufferRef)CMBufferQueueDequeueAndRetain(queue);
        CHECK(still && CVPixelBufferGetWidth(CMSampleBufferGetImageBuffer(still)) == 4032 && [((__bridge NSDictionary *)CMGetAttachment(still, CFSTR("MetadataDictionary"), NULL))[@"SettingsID"] intValue] == 41, "still");
        if (still) CFRelease(still);
        /* The camera falls silent and fails, then comes back. */
        quiet = 5; usleep(900000); int then = seen[0]; usleep(200000); CHECK(seen[0] > then, "after the silence %d %d", then, seen[0]);
        /* A receiver that keeps its buffers gets no more than six. */
        RUN(b, stop); RUN(a, stop); usleep(200000); then = seen[0]; usleep(150000);
        CHECK(seen[0] == then && !on && starts == stops, "off: %d %d, %llu %llu", then, seen[0], starts, stops);
        NSMutableArray *kept = [NSMutableArray array];
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)t; [kept addObject:(__bridge id)p]; } } });
        RUN(a, start); usleep(500000); CHECK(kept.count >= 4 && kept.count <= 6, "kept %lu", (unsigned long)kept.count);
        /* The front camera alone: grey, and the camera is not used. */
        RUN(a, stop); usleep(100000); uint64_t had = starts; RUN(front, start); usleep(300000);
        CHECK(seen[2] > 4 && starts == had, "front %d", seen[2]);
        for (int i = 0; i < 40; i++) { RUN(a, start); usleep(3000); RUN(a, stop); }
        RUN(front, stop); usleep(200000); CHECK(!on && starts == stops, "at the end %llu %llu", starts, stops);
        table_of(b)->base->invalidate(b); (void)get(b, @"PortType", -12785); CHECK(table_of(b)->stream->start(b) == -12785, "start after the end");
        table_of(a)->base->invalidate(a);
        CFRelease(queue);
        printf("camera plug-in: %s, %d of the iPhone's formats found\n", bad ? "FAILED" : "ok", matched);
        pools = nil; streams = nil; CFRelease(device);
    }
    return bad != 0;
}
void camera_install_hooks(void) {}
