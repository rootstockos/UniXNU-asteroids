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
#include "camera_processor.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)

/* --- the service --- */
enum { STEP = 0xf00000 };
static uint8_t *frames, *scene[4];
static uint64_t lit_;           /* the frame when the exposure was changed last; a camera starts with the right one, or with one that is changed */
static uint64_t begun_;         /* the frame at the start: a search waits 30 for the exposure, not longer */
static bool sought_;            /* the lens was sent somewhere since the start */
static uint64_t rear_;      /* what the rear cameras were last exposed with */
static _Atomic uint64_t number_, exposure_ = 32000, starts, stops, quiet, exposed;
static _Atomic bool on;
static _Atomic int pace_ = 8000;  /* microseconds until the next frame is there */
static _Atomic uint64_t stamps_[8];     /* when the last frames were taken */
static _Atomic int camera_ = -1, dead = -1, silent = -1, used[4], lens_ = 512, aim_ = 512, depth_;    /* the one that runs, one that does not start, one that gives nothing */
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
/* The main camera's part around the middle, as sharp as the lens is near depth_. */
static void sharpen(uint8_t *f) {
    static uint8_t rows[2][5120];
    const int off = abs(lens_ - depth_) / 4, size = 64;
    for (int i = 0; i < 2; i++) for (int x = 0; x < 1020; x++) {
        const int at = x % size, edge = at < size / 2 ? at : size - at, side = (x / size + i) & 1;
        const float part = off ? fminf(1, .5f + .5f * (float)edge / (float)off) : 1, v = 60 + (side ? 40 : -40) * (2 * part - 1);
        uint8_t *p = rows[i] + x * 5; p[0] = p[1] = p[2] = p[3] = (uint8_t)(16 + v), p[4] = 0;
    }
    for (int y = 800; y < 2272; y++) memcpy(f + (size_t)y * shape[2].line, rows[y / 256 & 1], 5100);
}
/* A place full of detail, as the main camera sees it, and as the tele camera does: x, y are values of the main picture at half the size, from its middle. */
static const struct { float scale, right, down; } beside_ = { 2.1f, .022f, -.016f };
static float detail(float x, float y) {
    float sum = .5f, by = .5f;
    for (float size = 300; size > 12; size /= 2, by *= .7f) {
        const float u = x / size + 500, v = y / size + 500; const int i = (int)u, j = (int)v; const float a = u - (float)i, b = v - (float)j; float c[4];
        for (int k = 0; k < 4; k++) { uint32_t n = (uint32_t)(i + (k & 1)) * 374761393u + (uint32_t)(j + (k >> 1)) * 668265263u; n = (n ^ n >> 13) * 1274126177u; c[k] = (float)((n ^ n >> 16) & 255) / 255; }
        sum += by * ((c[0] * (1 - a) + c[1] * a) * (1 - b) + (c[2] * (1 - a) + c[3] * a) * b - .5f);
    }
    return fminf(fmaxf(sum, .05f), 1);
}
/* What each sensor makes of red and blue, as parts of green; 1 and 1: every value is the same, as elsewhere here. */
static const struct { float red, blue; } cast_[3] = { { .60f, .62f }, { .77f, .58f }, { .72f, .51f } };
static void furnish(int which) {
    const int w = (int)shape[which].width / 4, h = (int)shape[which].height / 4;
    dispatch_apply((size_t)h, dispatch_get_global_queue(0, 0), ^(size_t y) {
        uint8_t *f = scene[which] + 4 * y * shape[which].line;
        for (int x = 0; x < w; x++) {
            float dx = 2 * (float)x + 1 - (float)w, dy = 2 * (float)y + 1 - (float)h;
            if (which == 1) dx = dx / beside_.scale + beside_.right * 2040, dy = dy / beside_.scale + beside_.down * 2040;
            if (!which) dx *= 5.1f, dy *= 5.1f;      /* its half is as wide as all of the main one's */
            const float light = (which == 1 ? 70 : 110) * detail(dx, dy);
            /* What is in the middle is redder than the rest: the tele camera's average is another one. */
            const float redder = fabsf(dx) < 480 && fabsf(dy) < 360 ? 1.2f : .95f;
            for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) {
                /* shape[].colours: 0 red green, 1 green red, 2 green blue. */
                const int row = i & 1, odd = k & 1, green = which ? row == odd : row != odd, red = which == 1 ? row : which == 2 ? !row : !row;
                f[(size_t)i * shape[which].line + (size_t)(5 * x + k)] = (uint8_t)(16.5f + light * (green ? 1 : red ? cast_[which].red * redder : cast_[which].blue));
            }
        }
    });
}
/* With lamp_ the picture is as bright as the exposure makes it: 1 is scene[] as it is at the longest one of the main camera. The others get less light. */
static _Atomic int shine_, shone_[4] /* off, the torch, before a photo, for it */, refuse_; static float ours_; static float lamp_; static const float gets_[4] = { .87f, 110 / 70.f / 2.4f /* furnish() has it darker already */, 1, 1 };
static void expose(int buffer) {
    static float made[3]; static int of[3]; static uint32_t starts_[3];
    const int which = camera_; const float by = (lamp_ + ours_ * (float)shine_ / 600) * gets_[which] * (float)exposure_ / (float)PICTURE_EXPOSURE_MAX;
    if (!(lamp_ > 0) || (made[buffer] == by && of[buffer] == which && starts_[buffer] == (uint32_t)used[which])) return;
    made[buffer] = by, of[buffer] = which, starts_[buffer] = (uint32_t)used[which];
    uint8_t to[256]; for (int i = 0; i < 256; i++) to[i] = (uint8_t)(i <= 16 ? i : fminf(255, 16.5f + (float)(i - 16) * by));
    const uint8_t *table = to; const size_t line = shape[which].line;
    dispatch_apply(shape[which].height / 8, dispatch_get_global_queue(0, 0), ^(size_t y) {
        const uint8_t *from = scene[which] + 8 * y * line; uint8_t *f = frames + (size_t)buffer * STEP + 8 * y * line;
        for (size_t i = 0; i < 8 * line; i++) f[i] = table[from[i]];
    });
}
/* What the app shows at a zoom of 2, 480x360, from the middle half of the main camera's picture or from all of the tele camera's. */
static uint8_t shown[2][360][480]; static double tone_[2][2], bright_[2]; static _Atomic int wanted = -1;
static void show(CVPixelBufferRef b, bool near) {
    const int which = wanted;
    if (which < 0 || CVPixelBufferGetPlaneCount(b) != 2 || which != near) return;
    CVPixelBufferLockBaseAddress(b, 1);
    const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(b, 0); const size_t row = CVPixelBufferGetBytesPerRowOfPlane(b, 0);
    for (int y = 0; y < 360; y++) for (int x = 0; x < 480; x++) {
        const double u = near ? 3 * x + 1 : 720 + 1.5 * (x - 239.5) - .5, v = near ? 3 * y + 1 : 540 + 1.5 * (y - 179.5) - .5; const int i = (int)u, k = (int)v;
        shown[which][y][x] = (uint8_t)((from[(size_t)k * row + (size_t)i] * (1 - u + i) + from[(size_t)k * row + (size_t)i + 1] * (u - i)) * (1 - v + k) +
                                       (from[(size_t)(k + 1) * row + (size_t)i] * (1 - u + i) + from[(size_t)(k + 1) * row + (size_t)i + 1] * (u - i)) * (v - k));
    }
    /* Its colours, of the middle: Cb and Cr, as they are where the brightness is 128. */
    const uint8_t *tones = CVPixelBufferGetBaseAddressOfPlane(b, 1); const size_t line = CVPixelBufferGetBytesPerRowOfPlane(b, 1), far = near ? 2 : 1;
    double sum[2] = { 0, 0 }, bright = 0;
    for (size_t y = 0; y < 200; y++) for (size_t x = 0; x < 240; x++) bright += from[2 * (270 + y * far - 100 * far) * row + 2 * (360 + x * far - 120 * far)] / 48000.; for (size_t y = 0; y < 200; y++) for (size_t x = 0; x < 240; x++) for (size_t k = 0; k < 2; k++) sum[k] += tones[(270 + y * far - 100 * far) * line + 2 * (360 + x * far - 120 * far) + k];
    bright_[which] = bright;
    for (int k = 0; k < 2; k++) tone_[which][k] = 128 + (sum[k] / 48000 - 128) * 128 / bright;
    CVPixelBufferUnlockBaseAddress(b, 1);
    wanted = -1;
}
/* By how many of its 480 columns and rows the picture jumps there, a quarter of it in size. */
static double jump(int left, int top) {
    double best = -2; int to[2] = { 99, 99 };
    for (int dy = -24; dy <= 24; dy++) for (int dx = -24; dx <= 24; dx++) {
        double a = 0, b = 0, aa = 0, bb = 0, ab = 0; const double n = 120 * 90;
        for (int y = top; y < top + 90; y++) for (int x = left; x < left + 120; x++) { const double p = shown[0][y][x], q = shown[1][y + dy][x + dx]; a += p, b += q, aa += p * p, bb += q * q, ab += p * q; }
        const double like = (ab - a * b / n) / sqrt((aa - a * a / n) * (bb - b * b / n) + 1e-9);
        if (like > best) best = like, to[0] = dx, to[1] = dy;
    }
    CHECK(best > .8, "nothing alike at %d %d: %.2f", left, top, best);
    return hypot(to[0], to[1]);
}
static double jumps(void) { double most = 0; for (int i = 0; i < 4; i++) most = fmax(most, jump(i & 1 ? 330 : 30, i & 2 ? 240 : 30)); return most; }
static NSArray *kept_ = nil, *tint_ = nil; static _Atomic int keeps, tinted;
CFPropertyListRef test_kept(CFStringRef k, CFStringRef a) { (void)k; (void)a; return CFBridgingRetain(@[ @1, @"no number" ]); }
void test_keep(CFStringRef k, CFPropertyListRef v, CFStringRef a) {
    (void)a;
    if (CFEqual(k, CFSTR("AsteroidsCameraTint"))) { tint_ = (__bridge NSArray *)v, tinted++; return; }
    CHECK(CFEqual(k, CFSTR("AsteroidsCameraAlign")), "another key"); kept_ = (__bridge NSArray *)v, keeps++;
}
Boolean test_kept_now(CFStringRef a) { (void)a; return true; }
io_service_t test_get(mach_port_t m, CFDictionaryRef d) { (void)m; CFRelease(d); return 77; }
kern_return_t test_open(io_service_t s, task_port_t t, uint32_t k, io_connect_t *c) { (void)s; (void)t; (void)k; *c = 78; return 0; }
kern_return_t test_release(io_object_t o) { (void)o; return 0; }
kern_return_t test_close(io_connect_t c) { (void)c; return 0; }
/* With PROCESSOR set there is a picture processor; it is busy for the first pictures, and now and then. */
static uint8_t *room_; static _Atomic int made_, large_ /* of 12 million pixels, as iOS wants its previews */;
kern_return_t test_draw(mach_port_t c, uint32_t sel, const uint64_t *in, uint32_t n, const void *ask, size_t bytes, uint64_t *out, uint32_t *m, void *more, size_t *l) {
    static int asked;
    (void)c; (void)in; (void)more; (void)l;
    CHECK(room_ && sel == AppleCameraDraw && !n && *m == 4 && bytes == sizeof(struct asteroids_camera_drawing), "drawing");
    if (asked++ < 5 || asked % 50 == 0) return kIOReturnError;
    const int rc = processor_model(room_, ask, out);
    CHECK(!rc, "what the processor cannot do");
    if (!rc && ((const struct asteroids_camera_drawing *)ask)->out_width == 4032) large_++;
    made_++;
    return rc ? kIOReturnError : 0;
}
kern_return_t test_map(io_connect_t c, uint32_t type, task_port_t t, mach_vm_address_t *a, mach_vm_size_t *s, IOOptionBits o) {
    (void)c; (void)t; (void)o;
    if (type) { if (!getenv("PROCESSOR")) return kIOReturnBadArgument; CHECK(type == 1 && !(o & kIOMapReadOnly), "memory %u", type); room_ = calloc(1, 0x1c00000); *a = (mach_vm_address_t)room_; *s = 0x1c00000; return 0; }
    frames = calloc(3, STEP);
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
        CHECK(n == 3 && *m == 5 && which < 4 && which != camera_, "started twice");
        CHECK(in[1] >= PICTURE_EXPOSURE_MIN && in[1] <= PICTURE_EXPOSURE_MAX && in[2] <= 1023, "started with %llu, %llu", in[1], in[2]);
        if (which != 3) {CHECK(!rear_ || (in[1] <= rear_ * 8 && rear_ <= in[1] * 8), "camera %d starts with the exposure %llu, not %llu", which, in[1], rear_); rear_ = in[1];}
        if (which == dead) return kIOReturnError;
        starts += !on, on = true, camera_ = which, lens_ = 512, aim_ = (int)in[2], used[which]++, exposure_ = in[1], lit_ = 0, begun_ = number_, sought_ = false;
        for (int i = 0; i < 3; i++) memcpy(frames + i * STEP, scene[which], (size_t)shape[which].line * shape[which].height);
        out[0] = shape[which].width, out[1] = shape[which].height, out[2] = shape[which].width / 4 * 5, out[3] = STEP, out[4] = shape[which].colours; return 0;
    }
    case AppleCameraStop: CHECK(on, "stopped twice"); on = false, camera_ = -1, stops++; return 0;
    case AppleCameraExpose: CHECK(n == 1 && in[0] >= PICTURE_EXPOSURE_MIN && in[0] <= PICTURE_EXPOSURE_MAX, "exposure %llu", in[0]); exposure_ = in[0]; if (camera_ != 3) rear_ = in[0]; exposed++; lit_ = number_; return 0;
    case AppleCameraFocus: CHECK(n == 1 && on && (camera_ == 1 || camera_ == 2) && in[0] >= 208 && in[0] <= 960, "focus %llu of %d", in[0], camera_);
        CHECK(sought_ || number_ >= lit_ + 3 || number_ >= begun_ + 30, "a search %llu frames after a change of the exposure", number_ - lit_); sought_ = true; aim_ = (int)in[0]; return 0;
    case AppleCameraLight: CHECK(n == 2 && in[0] <= 600 && (in[0] > 150) == (in[1] != 0) && in[1] <= 640, "light %llu %llu", in[0], in[1]);
        if (refuse_ && in[0]) { shine_ = 0; return kIOReturnError; }
        shine_ = (int)in[0]; shone_[!in[0] ? 0 : in[0] < 150 ? 1 : in[0] == 150 ? 2 : 3]++; return 0;
    case AppleCameraNext:
        CHECK(n == 2 && *m == 5 && on, "next %u %u", n, *m);
        if (camera_ == silent) { usleep((useconds_t)in[1] * 1000); return kIOReturnTimeout; }
        if (quiet) { quiet--; usleep(20000); return quiet % 2 ? kIOReturnTimeout : kIOReturnError; }
        usleep((useconds_t)pace_);
        {
            const int was = lens_;
            lens_ = aim_ > lens_ + 128 ? lens_ + 128 : aim_ < lens_ - 128 ? lens_ - 128 : aim_;
            out[4] = camera_ == 1 || camera_ == 2 ? (uint64_t)lens_ | (lens_ != was ? ASTEROIDS_CAMERA_LENS_MOVED : 0) : ASTEROIDS_CAMERA_NO_LENS;
            if (depth_ && camera_ == 2) sharpen(frames + (number_ + 1) % 3 * STEP);
            expose((int)((number_ + 1) % 3));
        }
        number_++; out[0] = number_ % 3, out[1] = number_, out[2] = stamps_[number_ % 8] = mach_absolute_time(), out[3] = exposure_; return 0;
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
        static _Atomic int seen[3], wrong; static double level, corner[3], centre[3], zoomed[3]; static _Atomic int dim_; static _Atomic int status[3], stable[3], ended[3], place[3], command, early; static CMTime before[3];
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
                if (!i) show(b, zoomed[0] == 2);
                if ([m[@"FocusPeakSumArray"] count] != 16 || !m[@"AFStatus"] || !m[@"AFStable"]) wrong++;
                status[i] = [m[@"AFStatus"] intValue], stable[i] = [m[@"AFStable"] intValue], ended[i] = status[i] == 2 ? 0 : [m[@"FocusNowCommandID"] intValue], place[i] = [m[@"LogicalFocusLensPosition"] intValue];
                /* The first frame that knows of a request is one of its search. */
                if (!i && [m[@"FocusNowCommandID"] intValue] != command) { command = [m[@"FocusNowCommandID"] intValue]; early += command > 70 && status[0] != 2; }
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
        /* Until the photo's file is finished the preview gets every third frame, and all of them again after that or when it takes too long. */
#define COUNTED(n) do { const int from = seen[0]; usleep(600000); n = seen[0] - from; } while (0)
        int few, all, again; pace_ = 33000; COUNTED(few); camera_photo_done(); COUNTED(all);
        set(a, @"StillImageCaptureNow", @{ @"SettingsID": @42 }); usleep(200000); COUNTED(again); CHECK(few > 1 && few * 3 < all * 2 && again * 3 < all * 2, "while a photo waits %d %d, after it %d", few, again, all);
        still = (CMSampleBufferRef)CMBufferQueueDequeueAndRetain(queue); CHECK(still, "second still"); if (still) CFRelease(still);
        usleep(2000000); COUNTED(again); CHECK(again * 2 > all, "a photo that never ends %d of %d", again, all); pace_ = 8000;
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
        set(a, @"ZoomFactor", @1.9); SHOWS(2, "1.9x"); set(a, @"ZoomFactor", @1.96); SHOWS(1, "nearly 2x"); set(a, @"ZoomFactor", @2); SHOWS(1, "2x"); CHECK(zoomed[0] == 2, "no label");
        set(a, @"ZoomFactor", @1.92); SHOWS(1, "1.92x"); set(a, @"ZoomFactor", @1.7); SHOWS(2, "1.7x"); CHECK(!zoomed[0], "still a label");
        /* The focus: it finds the place by itself, then for a request, whose number comes with the first frame after it; held, by hand and free again. */
#define UNTIL(c) do { int left = 2000; while (!(c) && left--) usleep(10000); CHECK(c, "status %d, ended %d, lens %d of %d, place %d", status[0], ended[0], lens_, depth_, place[0]); } while (0)
#define FRAMES(n) do { const int from = seen[0]; int left = 2000; while (seen[0] < from + (n) && left--) usleep(10000); } while (0)
        RUN(a, stop); usleep(100000); depth_ = 610; set(a, @"ZoomFactor", @1); status[0] = 0;
        /* Without AutoFocusNow a tap only locks: CMCapture sends LockAFNow and never the FocusNow after it (2026-12-25, on the phone). */
        NSDictionary *has = get(a, @"SupportedPropertiesDictionary", 0);
        CHECK(has[@"AutoFocusNow"] && has[@"FocusNow"] && has[@"LockAFNow"], "no search for a tap");
        set(a, @"FocusNow", @{ @"LockAfterFocus": @NO, @"CommandID": @1 }); RUN(a, start);
        UNTIL(status[0] == 2); UNTIL(status[0] == 1); CHECK(abs(lens_ - depth_) < 8 && stable[0] && ended[0] == 1, "found %d", lens_);
        CHECK(abs(place[0] - (lens_ - 208) * 255 / 752) <= 1, "told %d for %d", place[0], lens_);
        set(a, @"AFWindowParams", @[ @{ @"hStart": @350, @"vStart": @350, @"width": @200, @"height": @200, @"weight": @1 } ]);
        set(a, @"LockAFNow", nil); set(a, @"FocusNow", @{ @"LockAfterFocus": @YES, @"CommandID": @77 });
        UNTIL(status[0] == 2); CHECK(!ended[0] && !stable[0], "too early"); UNTIL(ended[0] == 77); CHECK(abs(lens_ - depth_) < 8, "asked for, %d", lens_);
        depth_ = 300; FRAMES(60); CHECK(abs(lens_ - 610) < 8 && status[0] == 1, "locked, %d", lens_);
        set(a, @"ContinuousAutoFocusNow", nil); UNTIL(abs(lens_ - 300) < 8 && status[0] == 1);
        set(a, @"ManualFocusNow", @255); UNTIL(lens_ == 960 && place[0] == 255); FRAMES(60); CHECK(lens_ == 960, "by hand %d", lens_);
        set(a, @"FocusNow", @{ @"LockAfterFocus": @NO, @"CommandID": @78 }); UNTIL(ended[0] == 78 && abs(lens_ - 300) < 8);
        for (int i = 0; i < 12; i++) { usleep((useconds_t)(i * 5100 % 23000)); set(a, @"FocusNow", @{ @"LockAfterFocus": @NO, @"CommandID": @(80 + i) }); UNTIL(ended[0] == 80 + i); }
        CHECK(!early, "%d of 14 searches ended with the frame before them", early);
        /* To another camera and back: the lens is where it was, and no search holds anything up. One nobody asked for holds up photos for a second at most.
         * Only a few frames there: what the other camera sees here is no scene, and after its own search it would pass on a wrong exposure. */
        set(a, @"ContinuousAutoFocusNow", nil); FRAMES(20); set(a, @"ZoomFactor", @2); UNTIL(camera_ == 1); FRAMES(3);
        set(a, @"ZoomFactor", @1); SHOWS(2, "1x for the focus"); int moved = 0;
        for (int i = 0; i < 20; i++) { FRAMES(1); moved += abs(lens_ - 300) >= 8; }
        CHECK(moved <= 6 && status[0] == 1, "searches again after 2x: %d of 20 frames, status %d", moved, status[0]);
        depth_ = 700; int waits = 0, most = 0;
        for (int i = 0; i < 150; i++) { FRAMES(1); waits = status[0] == 2 ? waits + 1 : 0; most = waits > most ? waits : most; }
        CHECK(abs(lens_ - 700) < 8 && most > 5 && most <= 36, "by itself: at %d, held up for %d frames", lens_, most); depth_ = 300;
        /* A camera whose lens stays where it is answers at once. */
        RUN(front, start); SHOWS(3, "front for the focus"); set(front, @"FocusNow", @{ @"CommandID": @5 }); UNTIL(ended[2] == 5); CHECK(place[2] == 128, "%d", place[2]); RUN(front, stop);
        depth_ = 0; usleep(100000);
        /* From 1x to 2x without a jump: the first switch shows how far the two are apart, and the next ones start from there, there and back. */
        RUN(a, stop); usleep(100000); furnish(1), furnish(2), furnish(0); lamp_ = .8f;
        set(a, @"ZoomFactor", @1); RUN(a, start); SHOWS(2, "1x for the switch"); FRAMES(60);
#define SHOWN(w) do { wanted = (w); int left = 1000; while (wanted >= 0 && left--) usleep(5000); CHECK(wanted < 0, "no picture"); } while (0)
        double jumped[4], toned[4], lit[4]; int learned = tinted;
#define TONES hypot(tone_[0][0] - tone_[1][0], tone_[0][1] - tone_[1][1])
        for (int i = 0; i < 4; i++) {
            const int before = keeps;
            if (i == 3) { SHOWN(1); set(a, @"ZoomFactor", @1.88); SHOWS(2, "back to 1.88x"); FRAMES(3); SHOWN(0); jumped[i] = jumps(), toned[i] = TONES, lit[i] = bright_[0] / bright_[1]; break; }
            set(a, @"ZoomFactor", @1); SHOWS(2, "1x again for the switch"); FRAMES(8);
            set(a, @"ZoomFactor", @1.945); FRAMES(3); SHOWN(0);
            set(a, @"ZoomFactor", @2); SHOWS(1, "2x for the switch"); FRAMES(3); SHOWN(1); jumped[i] = jumps(), toned[i] = TONES, lit[i] = bright_[1] / bright_[0];
            int left = 1000; while (keeps == before && left--) usleep(10000);
            CHECK(keeps == before + 1 && kept_.count == 14 && [kept_[1] intValue] == i + 1, "learned %d", keeps - before);
        }
        CHECK(jumped[0] > 10 && jumped[1] < 1.5 && jumped[2] < 1.5 && jumped[3] < 3 /* at 1.88 it is a sixteenth of the way back */, "the picture jumps by %.1f, %.1f, %.1f, and back by %.1f of 480", jumped[0], jumped[1], jumped[2], jumped[3]);
        CHECK(tone_[0][1] > 131 && toned[0] < 4.5 /* only the maker's numbers so far */ && toned[1] < 1.5 && toned[2] < 1.5 && toned[3] < 1.5, "the colours jump by %.1f, %.1f, %.1f, and back by %.1f of 255; %.1f %.1f", toned[0], toned[1], toned[2], toned[3], tone_[0][0], tone_[0][1]);
        CHECK(tinted >= learned + 3 && tint_.count == 17 && [tint_[5] intValue] >= 3 && fabs([tint_[6] doubleValue]) < .2, "colours learned %d", tinted - learned);
        printf("the colours by %.1f of 255, then %.1f and %.1f; back %.1f\n", toned[0], toned[1], toned[2], toned[3]);
        printf("the brightness x%.2f, then x%.2f and x%.2f; back x%.2f; of %.0f\n", lit[0], lit[1], lit[2], lit[3], bright_[0]);
        CHECK(fabs(lit[0] - 1) < .2 && fabs(lit[1] - 1) < .06 && fabs(lit[2] - 1) < .06 && fabs(lit[3] - 1) < .06, "the brightness jumps");
        CHECK(fabs(exp(1 + [tint_[8] doubleValue]) - 2.4) < .25, "the light the tele camera needs: x%.2f", exp(1 + [tint_[8] doubleValue]));
        /* To 0.5x and back, each with a stream of its own. */
        FRAMES(8); learned = tinted;
        for (int i = 0; i < 2; i++) { RUN(a, stop); RUN(b, start); SHOWS(0, "0.5x for the colours"); usleep(200000); RUN(b, stop); RUN(a, start); SHOWS(2, "1x for the colours"); FRAMES(12); }
        CHECK(tinted >= learned + 3 && [tint_[1] intValue] >= 3, "0.5x: colours learned %d", tinted - learned);
        printf("from 1x to 2x the picture jumped by %.1f%%, then %.1f%% and %.1f%%; back %.1f%%\n", jumped[0] / 4.8, jumped[1] / 4.8, jumped[2] / 4.8, jumped[3] / 4.8);
        /* A photo in the dark with the light, and one without; then with the torch on, and when the lights refuse. */
        CHECK(get(a, @"SupportedPropertiesDictionary", 0)[@"TorchLevel"] && get(b, @"SupportedPropertiesDictionary", 0)[@"TorchLevel"] && !get(front, @"SupportedPropertiesDictionary", 0)[@"TorchLevel"], "a torch in front");
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { NSDictionary *m = CFBridgingRelease(CVBufferCopyAttachment(p, CFSTR("MetadataDictionary"), NULL)); dim_ = [m[@"NormalizedSNR"] intValue]; taker(p, t); } } });
        set(a, @"StillImageBufferQueue", (__bridge id)queue);
        set(a, @"VideoOutputConfigurations", @{ @"StillImage": @{ @"Width": @4032, @"Height": @3024, @"PixelFormat": @(PICTURE_420F) } });
        lamp_ = 4; FRAMES(60); CHECK(dim_ == 25, "iOS thinks it is dark: %d", dim_);
        lamp_ = .02f, ours_ = 3; FRAMES(60); CHECK(dim_ == 10, "iOS does not know that it is dark: %d", dim_);
        const uint64_t usual = exposure_; const int first = shone_[3];
        for (int i = 0; i < 4; i++) {
            const bool light = i != 1; refuse_ = i == 3;
            if (i == 2) { set(a, @"TorchLevel", @.5); CHECK(shine_ == 80, "torch %d", shine_); FRAMES(40); }
            const int torch = shine_, photos_ = shone_[3];
            set(a, @"StillImageCaptureNow", @{ @"SettingsID": @(50 + i), @"FlashMode": light ? @"ForceFlashOn" : @"ForceFlashOff" });
            int left = 800; while (!(still = (CMSampleBufferRef)CMBufferQueueDequeueAndRetain(queue)) && left--) usleep(5000);
            CHECK(still, "photo %d never came", i); if (!still) continue;
            NSDictionary *m = (__bridge NSDictionary *)CMGetAttachment(still, CFSTR("MetadataDictionary"), NULL); CVPixelBufferRef p = CMSampleBufferGetImageBuffer(still);
            CVPixelBufferLockBaseAddress(p, 1); double sum = 0; const uint8_t *at = CVPixelBufferGetBaseAddressOfPlane(p, 0); const size_t row = CVPixelBufferGetBytesPerRowOfPlane(p, 0);
            for (size_t y = 0; y < 100; y++) for (size_t x = 0; x < 100; x++) sum += at[(y * 30 + 12) * row + x * 40 + 20] / 10000.;
            CVPixelBufferUnlockBaseAddress(p, 1);
            printf("photo %d: brightness %.0f after %.2f s, exposure %.4f s\n", i, sum, (800 - left) * .005, [m[@"ExposureTime"] doubleValue] * [m[@"Gain"] doubleValue]);
            CHECK([m[@"SettingsID"] intValue] == 50 + i && [m[@"GlobalShutterFlag"] intValue] == (light && !refuse_) && shone_[3] == photos_ + (light && !refuse_), "photo %d: %d, light %d", i, [m[@"GlobalShutterFlag"] intValue], shone_[3] - photos_);
            if (light && !refuse_) CHECK(sum > 70 && sum < 190, "photo %d: brightness %.0f", i, sum);
            CFRelease(still); FRAMES(6); CHECK(shine_ == (refuse_ ? 0 : torch), "afterwards %d, not %d", shine_, torch);
            camera_photo_done();
        }
        refuse_ = 0; set(a, @"TorchLevel", @0); FRAMES(60); CHECK(shone_[3] == first + 2 && exposure_ > usual / 2 && exposure_ < usual * 2, "afterwards the exposure is %llu, not %llu", exposure_, usual);
        set(a, @"TorchLevel", @1); CHECK(shine_ == 150, "torch %d", shine_); set(a, @"TorchLevel", @0); CHECK(!shine_, "torch %d", shine_);
        /* The camera stops in the middle of it. */
        set(a, @"StillImageCaptureNow", @{ @"SettingsID": @60, @"FlashMode": @"ForceFlashOn" }); FRAMES(3); CHECK(shine_ == 150, "before the photo %d", shine_); RUN(a, stop); usleep(200000); CHECK(!shine_ && !on, "left on: %d", shine_);
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": taker } }); ours_ = 0, lamp_ = .8f; RUN(a, start); FRAMES(20);
        RUN(a, stop); usleep(100000); lamp_ = 0; fill(scene[0], 0, 60), fill(scene[1], 1, 60), fill(scene[2], 2, 60); RUN(a, start);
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
        /* iOS puts away what the pictures go to once a stream has stopped: none may come after that, nor still be on its way in. */
        static _Atomic int open_, late, inside, handed;
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)p; (void)t; inside++; handed++; if (!open_) late++; usleep(2000); if (!open_) late++; inside--; } } });
        for (int i = 0; i < 60; i++) {
            const int before = handed; open_ = 1; RUN(a, start);
            int left = 2000; while (handed == before && left--) usleep(1000);
            usleep((unsigned)(i * 1700 % 34000)); RUN(a, stop);
            if (inside) late++;
            open_ = 0;
        }
        usleep(200000); CHECK(handed >= 60 && !late, "%d of %d pictures after the stop", late, handed);
        /* While a picture is handed over the next one is made ready, but only that one. */
        static _Atomic int slow, ahead[3];
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)p;
            usleep(150000);
            int newer = 0; for (int i = 0; i < 8; i++) newer += stamps_[i] && CMTimeCompare(CMClockMakeHostTimeFromSystemUnits(stamps_[i]), t) > 0;
            ahead[MIN(newer, 2)]++; slow++; } } });
        RUN(a, start); usleep(1500000); RUN(a, stop);
        CHECK(slow > 5 && ahead[1] == slow, "one ahead %d times of %d, none %d", ahead[1], slow, ahead[0]);
        /* The preview as iOS's camera app asks for it: 12 million pixels. With a processor nearly all of them have to come from it, whatever the zoom up to twice. */
        CVPixelBufferPoolRef large = NULL;
        CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)@{ (__bridge id)kCVPixelBufferWidthKey: @4032, (__bridge id)kCVPixelBufferHeightKey: @3024,
            (__bridge id)kCVPixelBufferPixelFormatTypeKey: @(PICTURE_420F), (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &large);
        static _Atomic int whole, dark, wrong_size;
        set(a, @"VideoOutputConfigurations", @{ @"PrimaryScaler": @{ @"Width": @4032, @"Height": @3024, @"PixelFormat": @(PICTURE_420F), @"BufferPool": (__bridge id)large } });
        set(a, @"BufferPoolsByOutput", @{ @"PrimaryScaler": (__bridge id)large });
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)t;
            CVPixelBufferLockBaseAddress(p, 1);
            const uint8_t *at = CVPixelBufferGetBaseAddressOfPlane(p, 0); const size_t row = CVPixelBufferGetBytesPerRowOfPlane(p, 0);
            if (CVPixelBufferGetWidth(p) != 4032 || CVPixelBufferGetHeight(p) != 3024) wrong_size++; else if (!at[1512 * row + 2016] || !at[3023 * row + 4031]) dark++;
            CVPixelBufferUnlockBaseAddress(p, 1); whole++; } } });
        const int made_before = large_;
        RUN(a, start); for (int i = 0; i < 4; i++) { set(a, @"ZoomFactor", @(1 + .3 * i)); usleep(400000); } RUN(a, stop); usleep(200000);
        CHECK(whole > 5 && !dark && !wrong_size && (!room_ || large_ - made_before >= whole - 3 - whole / 20), "large previews: %d, dark %d, of another size %d, %d by the processor", whole, dark, wrong_size, large_ - made_before);
        printf("previews of 12 million pixels: %d, of them %d by the processor\n", whole, large_ - made_before);
        CVPixelBufferPoolRelease(large);
        /* A receiver that stops the stream itself does not wait for itself. */
        static _Atomic int own; own = 0; const CFTypeRef self_ = a;
        set(a, @"VideoOutputHandlers", @{ @"PrimaryScaler": @{ @"PixelBufferHandler": ^(CVPixelBufferRef p, CMTime t) { (void)p; (void)t; if (!own++) table_of(self_)->stream->stop(self_); } } });
        const double asked = CFAbsoluteTimeGetCurrent(); RUN(a, start); { int left = 2000; while (!own && left--) usleep(1000); } usleep(100000);
        CHECK(own == 1 && CFAbsoluteTimeGetCurrent() - asked < 2.5, "stopped by its receiver: %d", own);
        usleep(200000); CHECK(!on && starts == stops, "at the end %llu %llu", starts, stops);
        table_of(b)->base->invalidate(b); (void)get(b, @"PortType", -12785); CHECK(table_of(b)->stream->start(b) == -12785, "start after the end");
        table_of(a)->base->invalidate(a);
        CFRelease(queue);
        CHECK(!room_ || made_ > 100, "the processor made %d", made_);
        printf("camera plug-in: %s, %d of the iPhone's formats found, %d pictures by the processor\n", bad ? "FAILED" : "ok", matched, made_);
        pools = nil; streams = nil; CFRelease(device);
    }
    return bad != 0;
}
void camera_install_hooks(void) {}
