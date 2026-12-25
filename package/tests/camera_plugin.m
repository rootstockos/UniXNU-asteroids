/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraPlugIn.m on the Mac: the real CoreMedia makes the objects, this file is the kernel's service and CMCapture. */
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <dlfcn.h>
#include "CameraPicture.h"
#include "CameraService.h"
#include "CameraPlugIn.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

/* --- the service --- */
enum { STEP = 0xf00000 };
static uint8_t *frames, *scene[4];
static _Atomic uint64_t number_, exposure_ = 32000, starts, stops, quiet, exposed;
static _Atomic bool on;
static _Atomic int camera_ = -1, dead = -1, silent = -1, used[4];    /* the one that runs, one that does not start, one that gives nothing */
static const struct { uint32_t width, height, line, colours; } shape[4] = { { 1600, 1200, 2000, 0 }, { 4096, 3072, 5120, 2 }, { 4080, 3072, 5104, 1 }, { 3280, 2464, 4112, 258 } };
#undef IOServiceGetMatchingService
/* The middle half is brighter than the edge; of the front camera, the sensor's lower half is dark. */
static void fill(uint8_t *f, int which, int level) {
    int h = (int)shape[which].height, w = (int)shape[which].width / 4;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        bool middle = y >= h / 4 && y < h - h / 4 && x >= w / 4 && x < w - w / 4;
        if (which == 3) middle = y < h / 2 + 200;
        uint8_t *p = f + (size_t)y * shape[which].line + x * 5; p[0] = p[1] = p[2] = p[3] = (uint8_t)(16 + (middle ? level : level / 4)), p[4] = 0;
    }
}
io_service_t test_get(mach_port_t m, CFDictionaryRef d) { (void)m; CFRelease(d); return 77; }
kern_return_t test_open(io_service_t s, task_port_t t, uint32_t k, io_connect_t *c) { (void)s; (void)t; (void)k; *c = 78; return 0; }
kern_return_t test_release(io_object_t o) { (void)o; return 0; }
kern_return_t test_close(io_connect_t c) { (void)c; return 0; }
kern_return_t test_map(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *a, mach_vm_size_t *s, IOOptionBits o) {
    (void)c; (void)type; (void)t; (void)o; frames = calloc(3, STEP);
    for (int i = 0; i < 4; i++) fill(scene[i] = calloc(1, STEP), i, 60);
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
    case AppleCameraStart: {
        int which = (int)in[0];
        CHECK(n == 1 && *m == 5 && which < 4 && which != camera_, "started twice");
        if (which == dead) return kIOReturnError;
        starts += !on, on = true, camera_ = which, used[which]++, exposure_ = 16000;
        for (int i = 0; i < 3; i++) memcpy(frames + i * STEP, scene[which], (size_t)shape[which].line * shape[which].height);
        out[0] = shape[which].width, out[1] = shape[which].height, out[2] = shape[which].width / 4 * 5, out[3] = STEP, out[4] = shape[which].colours; return 0;
    }
    case AppleCameraStop: CHECK(on, "stopped twice"); on = false, camera_ = -1, stops++; return 0;
    case AppleCameraExpose: CHECK(n == 1 && in[0] >= PICTURE_EXPOSURE_MIN && in[0] <= PICTURE_EXPOSURE_MAX, "exposure %llu", in[0]); exposure_ = in[0]; exposed++; return 0;
    case AppleCameraNext:
        CHECK(n == 2 && *m == 4 && on, "next %u %u", n, *m);
        if (camera_ == silent) { usleep((useconds_t)in[1] * 1000); return kIOReturnTimeout; }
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
        static _Atomic int seen[3], wrong; static double level, corner[3], centre[3], zoomed[3]; static CMTime before[3];
        static const uint32_t formats[] = { PICTURE_420F, PICTURE_420V, PICTURE_BGRA };
        void (^taker)(CVPixelBufferRef, CMTime) = nil;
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
                CVPixelBufferLockBaseAddress(b, 1);
                bool flat = CVPixelBufferGetPlaneCount(b) == 0; size_t row = flat ? CVPixelBufferGetBytesPerRow(b) : CVPixelBufferGetBytesPerRowOfPlane(b, 0);
                const uint8_t *at = flat ? CVPixelBufferGetBaseAddress(b) : CVPixelBufferGetBaseAddressOfPlane(b, 0);
                corner[i] = at[60 * row + (flat ? 4 : 1) * 80], centre[i] = at[540 * row + (flat ? 4 : 1) * 720];
                CVPixelBufferUnlockBaseAddress(b, 1);
                if (!i) { CVPixelBufferLockBaseAddress(b, 1); level = *(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, 0); CVPixelBufferUnlockBaseAddress(b, 1); }
                zoomed[i] = [m[@"ZoomFactor"] doubleValue];
                seen[i]++;
            };
            void (^sample)(CMSampleBufferRef) = ^(CMSampleBufferRef b) { if (!CMGetAttachment(b, CFSTR("MetadataDictionary"), NULL)) wrong++; take(CMSampleBufferGetImageBuffer(b), CMSampleBufferGetPresentationTimeStamp(b)); };
            if (!i) taker = take;
            set(o, @"VideoOutputHandlers", @{ @"PrimaryScaler": i == 1 ? @{ @"SampleBufferHandler": sample } : @{ @"PixelBufferHandler": take } });
        }
        CFTypeRef a = (__bridge CFTypeRef)streams[0], b = (__bridge CFTypeRef)streams[1], front = (__bridge CFTypeRef)streams[2];
#define RUN(o, w) CHECK(!table_of(o)->stream->w(o), #w)
        CHECK(!table_of(a)->stream->prepare(a), "prepare");
        RUN(a, start); RUN(b, start); RUN(a, start); usleep(500000);
        CHECK(seen[0] > 5 && seen[1] > 5 && !seen[2] && !wrong, "frames %d %d %d, wrong %d", seen[0], seen[1], seen[2], wrong);
        /* The one started last decides, the ultrawide camera: iOS's 1x camera shows the middle of its picture, its 0.5x camera all of it. */
        CHECK(fabs(corner[0] - centre[0]) < 8 && corner[1] < centre[1] - 30, "1x %.0f %.0f, 0.5x %.0f %.0f", corner[0], centre[0], corner[1], centre[1]);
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
        /* A video: one picture for the screen, the same for the file. */
        static CVPixelBufferRef screen; static _Atomic int pairs, unlike;
        set(b, @"VideoOutputConfigurations", @{ @"PrimaryScaler": @{ @"PixelFormat": @(PICTURE_420V) }, @"SecondaryScaler": @{ @"Width": @1440, @"Height": @1080, @"PixelFormat": @(PICTURE_420V), @"BufferPool": pools[1] } });
        set(b, @"VideoOutputsEnabled", @{ @"PrimaryScaler": @YES, @"SecondaryScaler": @YES });
        set(b, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)t; screen = CVPixelBufferRetain(p); } },
            @"SecondaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)t;
                if (!screen) return;
                CVPixelBufferLockBaseAddress(p, 1); CVPixelBufferLockBaseAddress(screen, 1);
                for (size_t k = 0; k < 2; k++) for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(p, k); y++)
                    unlike += p == screen || memcmp((char *)CVPixelBufferGetBaseAddressOfPlane(p, k) + y * CVPixelBufferGetBytesPerRowOfPlane(p, k),
                                                    (char *)CVPixelBufferGetBaseAddressOfPlane(screen, k) + y * CVPixelBufferGetBytesPerRowOfPlane(screen, k), 1440) != 0;
                CVPixelBufferUnlockBaseAddress(p, 1); CVPixelBufferUnlockBaseAddress(screen, 1);
                CVPixelBufferRelease(screen); screen = NULL; pairs++; } } });
        usleep(400000); CHECK(pairs > 5 && !unlike, "a video's pictures: %d, %d lines differ", pairs, unlike);
        /* A receiver that keeps its buffers gets no more than six. */
        RUN(b, stop); RUN(a, stop); usleep(200000); then = seen[0]; usleep(150000);
        CHECK(seen[0] == then && !on && starts == stops, "off: %d %d, %llu %llu", then, seen[0], starts, stops);
        NSMutableArray *kept = [NSMutableArray array];
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)t; [kept addObject:(__bridge id)p]; } } });
        RUN(a, start); usleep(500000); CHECK(kept.count >= 4 && kept.count <= 6, "kept %lu", (unsigned long)kept.count);
        RUN(a, stop); usleep(100000); [kept removeAllObjects];
        /* Each stream has its camera, and the one started last decides. */
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": taker } });
#define SHOWS(which, what) do { usleep(300000); CHECK(camera_ == (which), "%s: camera %d and not %d", what, camera_, which); } while (0)
        used[0] = used[1] = used[2] = used[3] = 0;
        RUN(a, start); SHOWS(2, "1x"); CHECK(!zoomed[0], "a label"); RUN(a, stop); SHOWS(-1, "off");
        RUN(b, start); SHOWS(0, "0.5x"); RUN(b, stop);
        RUN(front, start); SHOWS(3, "front"); then = seen[2]; usleep(200000); CHECK(seen[2] > then + 2 && !wrong, "front %d", seen[2] - then);
        CHECK(corner[2] < centre[2] - 20, "the front camera is upside down: %.0f %.0f", corner[2], centre[2]);
        RUN(a, start); SHOWS(2, "from the front one"); RUN(front, stop);
        /* From 2x on the tele camera, whose frames say that they are near; a little less and it stays, less and it goes. */
        set(a, @"ZoomFactor", @1.9); SHOWS(2, "1.9x"); set(a, @"ZoomFactor", @2); SHOWS(1, "2x"); CHECK(zoomed[0] == 2, "no label");
        set(a, @"ZoomFactor", @1.95); SHOWS(1, "1.95x"); set(a, @"ZoomFactor", @1.7); SHOWS(2, "1.7x"); CHECK(!zoomed[0], "still a label");
        /* A tele camera that does not work, then no main one: the next best. */
        dead = 1; set(a, @"ZoomFactor", @3); SHOWS(2, "3x without the tele camera"); CHECK(!zoomed[0], "a label for the main one"); RUN(a, stop); usleep(200000);
        set(a, @"ZoomFactor", @1); silent = 2; RUN(a, start); usleep(7000000); SHOWS(0, "1x without the main camera");
        then = seen[0]; usleep(200000); CHECK(seen[0] > then && fabs(corner[0] - centre[0]) < 8, "the middle of the ultrawide picture %.0f %.0f", corner[0], centre[0]);
        RUN(a, stop); usleep(200000); dead = 3; RUN(front, start); SHOWS(-1, "front without a camera"); then = seen[2]; usleep(200000);
        CHECK(seen[2] > then + 2 && fabs(corner[2] - centre[2]) < 1, "grey"); RUN(front, stop);
        /* A new start tries once more. */
        usleep(100000); dead = silent = -1; RUN(front, start); SHOWS(3, "front again"); RUN(front, stop); usleep(100000); RUN(a, start); SHOWS(2, "1x again"); set(a, @"ZoomFactor", @2); SHOWS(1, "2x again");
        RUN(a, stop); usleep(100000);
        for (int i = 0; i < 40; i++) { RUN(a, start); usleep(3000); RUN(a, stop); }
        usleep(200000); CHECK(!on && starts == stops, "at the end %llu %llu", starts, stops);
        table_of(b)->base->invalidate(b); (void)get(b, @"PortType", -12785); CHECK(table_of(b)->stream->start(b) == -12785, "start after the end");
        table_of(a)->base->invalidate(a);
        CFRelease(queue);
        printf("camera plug-in: %s, %d of the iPhone's formats found\n", bad ? "FAILED" : "ok", matched);
        pools = nil; streams = nil; CFRelease(device);
    }
    return bad != 0;
}
void camera_install_hooks(void) {}
