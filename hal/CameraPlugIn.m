/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* iOS 27's capture plug-in for this phone: /System/Library/MediaCapture/ISP.mediacapture.
 *
 * cameracaptured (CMCapture) loads it when the kernel publishes the class "AppleCamera" (package/CameraService.cpp) and calls
 * ISPCaptureDeviceCreate. It gets a FigCaptureDevice with one FigCaptureStream per camera of the iPhone this machine calls itself; the
 * streams' formats come from that iPhone's own list (streams.plist beside this file, scripts/build-camera-plugin.py). A thread
 * takes the frames of the camera that belongs to the running stream, converts them (CameraPicture.h) into the buffers CMCapture hands out,
 * and calls the handlers. This iPhone has no tele camera; from a zoom of 2 on the rear stream shows the phone's, and its frames say so. A camera
 * that does not work is replaced by the ultrawide one at the back, and by a plain grey at the front.
 *
 * The interface (the tables' layout and pointer authentication, the names and shapes of the properties CMCapture asks for) is from
 * camera/FuxiIspCapture.m of https://github.com/Mrioosts/UniXNU-fuxi, which found it for the same build, 24A446. */
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <os/log.h>
#include <pthread.h>
#include <ptrauth.h>
#include "CameraAlign.h"
#include "CameraFlash.h"
#include "CameraFocus.h"
#include "CameraPicture.h"
#include "CameraPlugIn.h"
#include "CameraService.h"
#include "CameraTint.h"

#ifndef CAMERA_STREAMS
#define CAMERA_STREAMS "/System/Library/MediaCapture/streams.plist"
#endif

enum { ErrorNotSupported = -12782, ErrorParameter = -12780, ErrorInvalidated = -12785 };

/* --- CoreMedia's private object model --- */
typedef CFTypeRef Object;
#if __has_feature(ptrauth_calls)
#define SIGNED_DATA(d) __ptrauth(ptrauth_key_process_independent_data, 1, d)
#define SIGNED_CODE(d) __ptrauth(ptrauth_key_function_pointer, 1, d)
#else   /* the test on the Mac */
#define SIGNED_DATA(d)
#define SIGNED_CODE(d)
#endif
typedef struct {
    uint64_t version;
    size_t storage;
    void *reserved;
    void (*SIGNED_CODE(0x3af8) invalidate)(Object);
    void (*SIGNED_CODE(0x5680) finalize)(Object);
    CFStringRef (*SIGNED_CODE(0xf18e) copyDebugDescription)(Object);
    OSStatus (*SIGNED_CODE(0x9725) copyProperty)(Object, CFStringRef, CFAllocatorRef, void *);
    OSStatus (*SIGNED_CODE(0x2724) setProperty)(Object, CFStringRef, CFTypeRef);
} BaseClass;
typedef struct {
    uint64_t version;
    OSStatus (*SIGNED_CODE(0x14b9) copySynchronizedStreamsGroup)(Object, CFArrayRef, CFTypeRef *);
    OSStatus (*SIGNED_CODE(0x0d64) requestControl)(Object, CFArrayRef, CFDictionaryRef);
    OSStatus (*SIGNED_CODE(0x8abf) relinquishControl)(Object, CFArrayRef, CFDictionaryRef);
} DeviceClass;
typedef struct {
    uint64_t version;
    OSStatus (*SIGNED_CODE(0x0d9f) start)(Object);
    OSStatus (*SIGNED_CODE(0x82f5) stop)(Object);
    OSStatus (*SIGNED_CODE(0xd980) addAttachments)(Object, CMSampleBufferRef, CFDictionaryRef);
    OSStatus (*SIGNED_CODE(0x1c5f) prepare)(Object);
} StreamClass;
typedef struct { uint64_t version; const BaseClass *SIGNED_DATA(0xb911) base; const DeviceClass *SIGNED_DATA(0xe0cc) device; } DeviceTable;
typedef struct { uint64_t version; const BaseClass *SIGNED_DATA(0xb911) base; const StreamClass *SIGNED_DATA(0x49c6) stream; } StreamTable;
typedef void (^PixelHandler)(CVPixelBufferRef, CMTime);
typedef void (^SampleHandler)(CMSampleBufferRef);

static OSStatus (*object_create)(CFAllocatorRef, const void *, CFTypeID, CFTypeRef *);
static void *(*object_storage)(CFTypeRef);
static CFTypeRef (*notification_center)(void);
static OSStatus (*notification_post)(CFTypeRef, CFStringRef, const void *, CFDictionaryRef);
static CFTypeID (*device_class)(void), (*stream_class)(void);

static bool resolve(void) {
    static dispatch_once_t once;
    static bool ok;
    dispatch_once(&once, ^{
        void *media = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
        void *device = dlopen("/System/Library/PrivateFrameworks/CMCaptureDevice.framework/CMCaptureDevice", RTLD_LAZY);
        object_create = (__typeof__(object_create))dlsym(media, "CMDerivedObjectCreate");
        object_storage = (__typeof__(object_storage))dlsym(media, "CMBaseObjectGetDerivedStorage");
        notification_center = (__typeof__(notification_center))dlsym(media, "CMNotificationCenterGetDefaultLocalCenter");
        notification_post = (__typeof__(notification_post))dlsym(media, "CMNotificationCenterPostNotification");
        device_class = (__typeof__(device_class))dlsym(device, "FigCaptureDeviceGetClassID");
        stream_class = (__typeof__(stream_class))dlsym(device, "FigCaptureStreamGetClassID");
        ok = object_create && object_storage && notification_center && notification_post && device_class && stream_class;
        camera_log("system functions: %s", ok ? "found" : "missing");
    });
    return ok;
}

/* --- the kernel's service --- */
static struct {
    os_unfair_lock lock;
    io_connect_t port;
    const uint8_t *frames;
    size_t size;
    uint8_t *drawing;           /* shared with the picture processor; NULL: there is none */
    size_t room;
} service = { .lock = OS_UNFAIR_LOCK_INIT };

static io_connect_t service_port(void) {
    os_unfair_lock_lock(&service.lock);
    if (!service.port) {
        io_service_t camera = IOServiceGetMatchingService(0, IOServiceMatching("AppleCamera"));
        kern_return_t rc = camera ? IOServiceOpen(camera, mach_task_self(), 0, &service.port) : kIOReturnNoDevice;
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        if (!rc) rc = IOConnectMapMemory64(service.port, 0, mach_task_self(), &address, &size, kIOMapAnywhere | kIOMapReadOnly);
        if (!rc) service.frames = (const uint8_t *)address, service.size = (size_t)size;
        else if (service.port) IOServiceClose(service.port), service.port = 0;
        if (!rc && !IOConnectMapMemory64(service.port, 1, mach_task_self(), &address, &size, kIOMapAnywhere)) service.drawing = (uint8_t *)address, service.room = (size_t)size;
        if (camera) IOObjectRelease(camera);
        if (rc) os_log_error(OS_LOG_DEFAULT, "[camera] service: 0x%x", rc);
    }
    io_connect_t port = service.port;
    os_unfair_lock_unlock(&service.lock);
    return port;
}

void camera_log(const char *format, ...) {
    char text[900];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (n <= 0) return;
    os_log_error(OS_LOG_DEFAULT, "[camera] %{public}s", text);
    io_connect_t port = service_port();
    size_t length = strlen(text);
    for (size_t at = 0; port && at < length; at += ASTEROIDS_CAMERA_LOG_LINE) {
        size_t part = length - at < ASTEROIDS_CAMERA_LOG_LINE ? length - at : ASTEROIDS_CAMERA_LOG_LINE;
        IOConnectCallStructMethod(port, AppleCameraLog, text + at, part, NULL, NULL);
    }
}

/* --- the lights beside the rear cameras --- */
/* The torch is on for as long as iOS says; a photo's light takes its place meanwhile. */
static struct {
    os_unfair_lock lock;
    unsigned torch, photo;      /* mA for each of the two */
    uint64_t turn;              /* of the torch */
} lamp = { .lock = OS_UNFAIR_LOCK_INIT };
static kern_return_t lamp_shine(void) {     /* locked */
    const unsigned ma = lamp.photo ?: lamp.torch;
    const uint64_t in[2] = { ma, ma > (unsigned)FLASH_TORCH_MA ? FLASH_MS : 0 };
    const io_connect_t port = service_port();
    const kern_return_t rc = port ? IOConnectCallScalarMethod(port, AppleCameraLight, in, 2, NULL, NULL) : kIOReturnNoDevice;
    if (rc) camera_log("light, %u mA: 0x%x", ma, rc);
    return rc;
}
/* The driver looks after the chip's heat and the battery whenever it is asked for light: so it is asked every two seconds. After ten without it the
 * kernel takes the light for forgotten; so this is not left to a queue that a busy phone may keep waiting. */
static void lamp_watch(uint64_t turn) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        os_unfair_lock_lock(&lamp.lock);
        const bool on = lamp.torch && lamp.turn == turn;
        if (on && !lamp.photo && lamp_shine()) lamp.torch = 0;
        const bool more = on && lamp.torch;
        os_unfair_lock_unlock(&lamp.lock);
        if (more) lamp_watch(turn);
    });
}
static bool lamp_torch(float level) {
    os_unfair_lock_lock(&lamp.lock);
    lamp.torch = level > 0 ? (unsigned)(10 + (FLASH_TORCH_MA - 10) * fminf(level, 1)) : 0;
    const uint64_t turn = ++lamp.turn;
    const bool ok = lamp.photo || !lamp_shine() || !lamp.torch;
    if (!ok) lamp.torch = 0;
    const bool watch = lamp.torch;
    os_unfair_lock_unlock(&lamp.lock);
    if (watch) lamp_watch(turn);
    return ok;
}
static bool lamp_photo(unsigned ma) {
    os_unfair_lock_lock(&lamp.lock);
    lamp.photo = ma;
    const bool ok = !lamp_shine();
    if (!ok) lamp.photo = 0;
    os_unfair_lock_unlock(&lamp.lock);
    return ok;
}

/* --- a camera --- */
@interface CameraStream : NSObject {
@public
    NSDictionary *about;            /* its entry in streams.plist */
    NSArray<NSDictionary *> *kinds; /* the formats there */
    NSArray *formats;               /* the same for CMCapture */
    os_unfair_lock lock;            /* for what follows */
    bool invalid, running, giving;  /* giving: a picture is just being handed to iOS */
    uint32_t runs;                  /* how often it was started */
    NSDictionary *outputs;          /* VideoOutputConfigurations */
    NSMutableDictionary *values;    /* the other properties as they were set */
    NSMutableArray<NSDictionary *> *stills;
    uint32_t spared;            /* frames, while a photo is being finished */
    CMTime last;
    /* What iOS wants of the focus, until the thread takes it: a search, or a place (0 to 255, else -1); and whether it stays there then. */
    bool search, held;
    int place, command, taken;      /* the number of its last FocusNow, and of the last one the thread knows of; 0: none */
    int told;                   /* what taken was when the frame that is being handed over was looked at */
    uint64_t sent, dropped, waited, turn;   /* turn: when it was started, among the others; pump.lock */
}
@end

static NSString *text4(uint32_t v) {
    char s[5] = { (char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v, 0 };
    return [NSString stringWithFormat:@"%s", s];
}
static int number(id v, int otherwise) { return [v respondsToSelector:@selector(intValue)] ? [v intValue] : otherwise; }
static NSDictionary *dictionary(id v) { return [v isKindOfClass:NSDictionary.class] ? v : nil; }

#define ALIGNMENT @"BufferPoolBytesPerRowAlignmentRequirement": @64, @"BufferPoolPlaneAlignmentRequirement": @4096

static NSArray<NSString *> *pixel_outputs(void) {
    return @[ @"PrimaryScaler", @"SecondaryScaler", @"IntermediateTap", @"StillImage", @"StillImageIntermediateTap", @"HueMap", @"SynthRefFusMap" ];
}
static NSArray<NSString *> *raw_outputs(void) {
    return @[ @"StillImageRaw", @"Raw", @"ProResRaw", @"SensorInterfaceRaw", @"SashimiRaw", @"SushiRaw", @"FocusPixelData" ];
}
#define RAW_BUFFER PICTURE_FOURCC('b', 'x', 'c', '8')

/* CMCapture reads the settings of these outputs before it sets any. */
static NSDictionary *metadata_default(uint32_t format) {
    return @{ @"Width": @256, @"Height": @256, @"PixelFormat": @(format), @"BytesPerRow": @(format == PICTURE_BGRA ? 1024 : 256),
              @"BufferPoolCountForCaptureStream": @4, ALIGNMENT };
}
static NSDictionary *default_outputs(void) {
    static NSDictionary *all;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSDictionary *mask = metadata_default(PICTURE_FOURCC('L', '0', '0', '8')), *thumbnail = metadata_default(PICTURE_BGRA);
        NSMutableDictionary *points = [mask mutableCopy], *tone = [thumbnail mutableCopy], *metadata = [@{ ALIGNMENT } mutableCopy];
        points[@"DataBufferSize"] = @65536;
        tone[@"PreLTMThumbnailEnabled"] = @NO;
        tone[@"PostLTMThumbnailEnabled"] = @YES;
        for (NSString *name in @[ @"HumanFullBodiesMask", @"HumanSkinsMask", @"HumanHairMask", @"SkyMask", @"FocusSegmentationMask", @"LightSourceMask", @"WeightSegmentMap" ])
            metadata[[name stringByAppendingString:@"Configuration"]] = mask;
        metadata[@"KeypointDescriptorDataConfiguration"] = points;
        metadata[@"LTMThumbnailConfiguration"] = tone;
        metadata[@"PreLTMThumbnailConfiguration"] = metadata[@"PostColorProcessingThumbnailConfiguration"] = thumbnail;
        NSMutableDictionary *outputs = [@{ @"Metadata": metadata, @"Depth": @{ ALIGNMENT }, @"PointCloud": @{ ALIGNMENT } } mutableCopy];
        for (NSString *name in [pixel_outputs() arrayByAddingObjectsFromArray:raw_outputs()]) outputs[name] = @{ ALIGNMENT };
        all = [outputs copy];
    });
    return all;
}

/* What CMCapture sets is added to what is there; NSNull takes a key away. A pool of the old size does not outlive a change of size. */
static NSDictionary *merged_outputs(NSDictionary *have, NSDictionary *set) {
    NSMutableDictionary *result = [have mutableCopy];
    [set enumerateKeysAndObjectsUsingBlock:^(NSString *name, id value, __unused BOOL *stop) {
        NSDictionary *incoming = dictionary(value);
        if (!incoming) {
            result[name] = value == NSNull.null ? default_outputs()[name] ?: @{ ALIGNMENT } : value;
            return;
        }
        NSMutableDictionary *output = [dictionary(result[name]) mutableCopy] ?: [@{ ALIGNMENT } mutableCopy];
        bool metadata = [name isEqualToString:@"Metadata"];
        if (!metadata && !incoming[@"BufferPool"])
            for (NSString *key in @[ @"Width", @"Height", @"PixelFormat" ])
                if (incoming[key] && ![incoming[key] isEqual:output[key]]) [output removeObjectForKey:@"BufferPool"];
        [incoming enumerateKeysAndObjectsUsingBlock:^(NSString *key, id v, __unused BOOL *end) {
            if (v == NSNull.null) [output removeObjectForKey:key];
            else if (metadata && dictionary(v) && [key hasSuffix:@"Configuration"]) {
                bool picture = [key containsString:@"Thumbnail"];
                NSMutableDictionary *all = [metadata_default(picture ? PICTURE_BGRA : PICTURE_FOURCC('L', '0', '0', '8')) mutableCopy];
                [all addEntriesFromDictionary:dictionary(output[key]) ?: @{}];
                [all addEntriesFromDictionary:v];
                output[key] = all;
            } else output[key] = v;
        }];
        result[name] = output;
    }];
    return result;
}

/* A format of streams.plist as an entry of SupportedFormatsArray. CMCapture finds the entry for a name in the iPhone's list by the
 * sensor's size, the frame rate, the binning and the front-end scaler: exact numbers. */
static NSDictionary *format_entry(NSDictionary *kind, NSDictionary *about) {
    int width = number(kind[@"FESWidth"], 0) ?: number(kind[@"SensorWidth"], 0), height = number(kind[@"FESHeight"], 0) ?: number(kind[@"SensorHeight"], 0);
    CMVideoFormatDescriptionRef description = NULL;
    if (CMVideoFormatDescriptionCreate(NULL, PICTURE_420F, width, height, NULL, &description)) return nil;
    NSDictionary *largest = @{ @"Width": @(width), @"Height": @(height), @"width": @(width), @"height": @(height) };
    NSMutableDictionary *output = [@{
        @"NativeWidth": @(width), @"NativeHeight": @(height),
        @"NativeWidthPostGeometricDistortionCorrection": @(width), @"NativeHeightPostGeometricDistortionCorrection": @(height),
        @"OutputWidthMinimum": @160, @"OutputWidthMaximum": @(width), @"OutputHeightMinimum": @120, @"OutputHeightMaximum": @(height),
        @"MaxOutputDimensions": largest, @"MinScaleFactor": @1.0, @"MaxScaleFactor": @16.0, @"MaxDownscaleFactor": @16.0,
        @"SupportedPixelFormats": @[ @(PICTURE_420F), @(PICTURE_420V), @(PICTURE_BGRA) ],
        @"StabilizationSupported": @NO, @"GeometricDistortionCorrectionSupported": @NO, @"StyleEngineSupported": @NO,
        @"CompressedStillImageCaptureSupported": @YES, @"FaceTrackingSupported": @YES, @"StreamingForegroundSegmentationSupported": @YES,
        @"VisionDataConfigurationSupported": @YES, ALIGNMENT } mutableCopy];
    NSMutableDictionary *raw = [output mutableCopy];
    raw[@"SupportedPixelFormats"] = @[ @(RAW_BUFFER), @(PICTURE_FOURCC('b', 'g', 'g', '4')), @(PICTURE_FOURCC('r', 'g', 'g', '4')),
        @(PICTURE_FOURCC('g', 'r', 'b', '4')), @(PICTURE_FOURCC('g', 'b', 'r', '4')) ];
    NSDictionary *(^part)(int, NSArray *) = ^NSDictionary *(int side, NSArray *pixels) {
        return @{ @"Supported": @YES, @"PostLTMThumbnailSupported": @YES, @"SupportedPixelFormats": pixels, ALIGNMENT,
                  @"MaxOutputDimensions": @{ @"width": @(side), @"height": @(side), @"Width": @(side), @"Height": @(side) } };
    };
    NSArray *pixels = @[ @(PICTURE_FOURCC('L', '0', '0', '8')), @(PICTURE_BGRA), @(PICTURE_420F) ];
    NSMutableDictionary *metadata = [@{ ALIGNMENT } mutableCopy], *outputs = [NSMutableDictionary dictionary];
    for (NSString *name in @[ @"HumanFullBodiesMask", @"HumanSkinsMask", @"HumanHairMask", @"SkyMask", @"FocusSegmentationMask", @"LightSourceMask", @"KeypointDescriptorData", @"WeightSegmentMap" ])
        metadata[name] = part(1024, pixels);
    for (NSString *name in @[ @"LTMThumbnail", @"PreLTMThumbnail", @"PostColorProcessingThumbnail" ]) metadata[name] = part(512, pixels);
    for (NSString *name in pixel_outputs()) outputs[name] = output;
    for (NSString *name in raw_outputs()) outputs[name] = raw;
    outputs[@"Metadata"] = metadata;
    bool binned = number(kind[@"Binned"], 0), sifr = number(kind[@"SIFREnabled"], 0);
    int focus = number(kind[@"AutoFocusSystem"], 2);
    NSMutableDictionary *entry = [@{
        @"FormatDescription": (__bridge_transfer id)description, @"PixelFormat": @(PICTURE_420F), @"Experimental": @NO,
        @"VideoMinFrameRate": @1.0, @"VideoMaxFrameRate": @(number(kind[@"MaxFrameRate"], 60) * 1.0), @"VideoFieldOfView": about[@"FieldOfView"],
        @"VideoMinIntegrationTime": @0.00001, @"VideoMaxIntegrationTime": @1.0, @"ISOBase": @50.0, @"DefaultAEMaxGain": @16.0,
        @"VideoScaleFactor": @1.0, @"VideoIsBinned": @(binned), @"VideoBinningFactorHorizontal": binned ? @2 : @1, @"VideoBinningFactorVertical": binned ? @2 : @1,
        @"SensorWidth": kind[@"SensorWidth"], @"SensorHeight": kind[@"SensorHeight"], @"SensorHDRMode": @0, @"QuadraBinningFactor": @0,
        @"SubBandSplitEnabled": @NO, @"FocusPixelDataSupported": @(focus == 2), @"AutoFocusSystem": @(focus), @"SIFREnabled": @(sifr),
        @"OptimizedForMidFrameSynchronization": @NO, @"SensorSigningEnabled": @NO, @"SupportedOutputs": outputs } mutableCopy];
    if (kind[@"FESWidth"]) entry[@"FrontEndScalerOutputWidth"] = kind[@"FESWidth"], entry[@"FrontEndScalerOutputHeight"] = kind[@"FESHeight"];
    if (sifr) entry[@"SIFRBinningFactor"] = kind[@"SIFRBinningFactor"];
    return entry;
}

/* CMCapture compares these with its own idea of them (+[BWVideoFormat colorSpacePropertiesWithSourceColorSpace:...]) and refuses others. */
static NSDictionary *color_of(uint32_t format, int width, int height, int space) {
    bool wide = space == 1 || space == 2 || space == 5, ten = format == PICTURE_X420 || format == PICTURE_XF20;
    CFStringRef primaries = kCVImageBufferColorPrimaries_ITU_R_709_2, matrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4, transfer = kCVImageBufferTransferFunction_ITU_R_709_2;
    if (format == PICTURE_420V && MAX(width, height) >= 960) {
        matrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2;
        if (wide) primaries = kCVImageBufferColorPrimaries_P3_D65;
    } else if (format == PICTURE_420F && wide) primaries = kCVImageBufferColorPrimaries_P3_D65;
    else if (ten && space == 3) {
        primaries = kCVImageBufferColorPrimaries_ITU_R_2020, matrix = kCVImageBufferYCbCrMatrix_ITU_R_2020, transfer = kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    } else if (ten && wide) {
        primaries = kCVImageBufferColorPrimaries_P3_D65, matrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2, transfer = kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    }
    return @{ (__bridge id)kCVImageBufferColorPrimariesKey: (__bridge id)primaries, (__bridge id)kCVImageBufferYCbCrMatrixKey: (__bridge id)matrix,
              (__bridge id)kCVImageBufferTransferFunctionKey: (__bridge id)transfer };
}

static CVPixelBufferPoolRef pool_of(id v) {
    return v && CFGetTypeID((__bridge CFTypeRef)v) == CVPixelBufferPoolGetTypeID() ? (__bridge CVPixelBufferPoolRef)v : NULL;
}

/* name, type, access, value when nothing was set. "=": copyProperty has it from elsewhere. */
typedef struct { NSString *__unsafe_unretained name, *__unsafe_unretained type, *__unsafe_unretained access; id __unsafe_unretained value; } Property;
#define EVERY_STREAM_PROPERTY(P) \
    P(@"PortType", @"String", @"ReadOnly", about[@"PortType"]) P(@"SupportedPropertiesDictionary", @"Collection", @"ReadOnly", nil) \
    P(@"SupportedFormatsArray", @"Collection", @"ReadOnly", formats) P(@"FormatIndex", @"Number", @"ReadWrite", @0) \
    P(@"MinimumFrameRate", @"Number", @"ReadWrite", @15.0) P(@"MaximumFrameRate", @"Number", @"ReadWrite", @30.0) \
    P(@"MaximumAllowedFrameRate", @"Number", @"ReadWrite", @60.0) P(@"ModuleInfo", @"Collection", @"ReadOnly", [self module]) \
    P(@"SensorID", @"Number", @"ReadOnly", about[@"SensorID"]) P(@"VideoOutputsEnabled", @"Collection", @"ReadWrite", @{}) \
    P(@"VideoOutputConfigurations", @"Collection", @"ReadWrite", outputs) P(@"VideoOutputHandlers", @"Collection", @"ReadWrite", @{}) \
    P(@"BufferPoolsByOutput", @"Collection", @"ReadWrite", @{}) P(@"StillImageCaptureNow", @"Collection", @"WriteOnly", nil) \
    P(@"StillImageCaptureNowAfterAutofocusTimeout", @"Collection", @"WriteOnly", nil) P(@"StillImageBufferQueue", @"BufferQueue", @"ReadWrite", nil) \
    P(@"VideoRecordingInProgress", @"Boolean", @"ReadWrite", @NO) P(@"MultipleOutputSupportEnabled", @"Boolean", @"ReadWrite", @YES) \
    P(@"FocalLength", @"Number", @"ReadOnly", about[@"FocalLength"]) P(@"LensFNumber", @"Number", @"ReadOnly", about[@"FNumber"]) \
    P(@"PixelSize", @"Number", @"ReadOnly", about[@"PixelSize"]) P(@"SensorDimensions", @"Collection", @"ReadOnly", [self dimensions]) \
    P(@"AEMaxGain", @"Number", @"ReadWrite", @16.0f) P(@"MemoryPoolID", @"Number", @"ReadWrite", @0) \
    P(@"WhiteBalanceGain", @"Collection", @"ReadOnly", (@{ @"Red": @1.0f, @"Green": @1.0f, @"Blue": @1.0f })) \
    P(@"SupportedColorSpaces", @"Collection", @"ReadOnly", @[ @0 ]) P(@"VideoOutputsColorInfo", @"Collection", @"ReadOnly", [self colors]) \
    P(@"GeometricDistortionCorrectedRects", @"Collection", @"ReadOnly", [self rectangles]) P(@"StyleEngineConfigurations", @"Collection", @"ReadWrite", @{}) \
    P(@"SensorRawOutputBufferPoolRequirements", @"Collection", @"ReadOnly", [self rawPool]) \
    P(@"ActiveNondisruptiveSwitchingFormatsSensorRawOutputBufferPoolRequirements", @"Collection", @"ReadOnly", @[ [self rawPool] ]) \
    P(@"SensorRawOutputBufferPool", @"BufferPool", @"ReadWrite", nil) P(@"SensorRawOutputBufferPools", @"Collection", @"ReadWrite", @{}) \
    P(@"SensorRawOutputRetainedBufferCount", @"Number", @"ReadWrite", @0) P(@"SensorRawOutputRetainedBufferCounts", @"Collection", @"ReadWrite", @{}) \
    P(@"MaximumFrameRateForSensorRawOutputBufferPoolRequirements", @"Number", @"ReadWrite", @30.0) P(@"SceneClassifierVersion", @"Number", @"ReadWrite", @0) \
    P(@"ColorSpace", @"Number", @"ReadWrite", @0) P(@"Streaming_YCbCrMatrix", @"String", @"ReadWrite", (__bridge id)kCVImageBufferYCbCrMatrix_ITU_R_709_2) \
    P(@"ZoomFactor", @"Number", @"ReadWrite", @1.0) P(@"MaxZoomFactor", @"Number", @"ReadOnly", @16.0) \
    P(@"MaxExposureDuration", @"Number", @"ReadWrite", @(1.0 / 30.0)) P(@"ExposureMode", @"Number", @"ReadWrite", @2) \
    P(@"FocusMode", @"Number", @"ReadWrite", @2) P(@"FocusNow", @"Collection", @"WriteOnly", nil) \
    P(@"AutoFocusNow", @"Collection", @"WriteOnly", nil) P(@"ContinuousAutoFocusNow", @"Collection", @"WriteOnly", nil) P(@"LockAFNow", @"Collection", @"WriteOnly", nil) P(@"ManualFocusNow", @"Number", @"WriteOnly", nil) \
    P(@"AFWindowParams", @"Collection", @"ReadWrite", @[]) P(@"AFSearchPositions", @"Collection", @"ReadWrite", @[]) P(@"MatrixFocusParams", @"Collection", @"ReadWrite", @{}) \
    P(@"AutoFocusMode", @"String", @"ReadWrite", @"AutoFocusModeMatrix") P(@"Apply3AWindowSettings", @"Boolean", @"ReadWrite", @NO) P(@"WhiteBalanceMode", @"Number", @"ReadWrite", @2) P(@"FlashMode", @"String", @"ReadWrite", @"ForceFlashOff") P(@"TorchLevel", @"Number", @"ReadWrite", @0.0f) \
    P(@"AEStability", @"Number", @"ReadWrite", @0) P(@"AEConvergenceSpeed", @"Number", @"ReadWrite", @0) P(@"ExposureBias", @"Number", @"ReadWrite", @0) \
    P(@"HistogramParams", @"Collection", @"ReadWrite", @{}) P(@"VideoStabilizationStrength", @"Number", @"ReadWrite", @0) \
    P(@"FrameMetadataEnabled", @"Boolean", @"ReadWrite", @YES) P(@"CameraChannelIndex", @"Number", @"ReadOnly", about[@"Channel"]) \
    P(@"ClientPriority", @"Number", @"ReadWrite", @0) P(@"Clock", @"Clock", @"ReadOnly", (__bridge id)CMClockGetHostTimeClock())

static NSDictionary *described(NSString *type, NSString *access) { return @{ @"PropertyType": type, @"ReadWriteStatus": access }; }
static NSDictionary *stream_properties(void) {
    static NSDictionary *all;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#define DESCRIBE(name, type, access, value) name: described(type, access),
        all = @{ EVERY_STREAM_PROPERTY(DESCRIBE) };
#undef DESCRIBE
    });
    return all;
}

/* The light is beside the rear cameras. */
static bool lit_side(CameraStream *s) { return ![s->about[@"PortType"] isEqual:@"PortTypeFront"]; }
static NSDictionary *properties_of(CameraStream *s) {
    if (lit_side(s)) return stream_properties();
    static NSDictionary *front;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableDictionary *some = [stream_properties() mutableCopy];
        [some removeObjectForKey:@"TorchLevel"];
        front = [some copy];
    });
    return front;
}

/* One line for each property that nobody expected. */
static void unexpected(const char *who, NSString *key) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static NSMutableSet *seen;
    os_unfair_lock_lock(&lock);
    NSString *line = [NSString stringWithFormat:@"%s %@", who, key];
    bool first = ![seen containsObject:line];
    if (!seen) seen = [NSMutableSet set];
    [seen addObject:line];
    os_unfair_lock_unlock(&lock);
    if (first) camera_log("property not known: %s", line.UTF8String);
}

@implementation CameraStream
- (NSDictionary *)kind {   /* locked, like all of these */
    NSUInteger i = (NSUInteger)number(values[@"FormatIndex"], 0);
    return kinds[i < kinds.count ? i : 0];
}
- (NSDictionary *)module {
    NSString *name = about[@"Name"];
    return @{ @"ModuleManufacturer": @"Asteroids", @"sensorID": about[@"SensorID"], @"SensorID": about[@"SensorID"], @"ModuleActuatorID": @0, @"ModuleLensID": @0,
              @"ModuleIntegratorID": @0, @"ModuleFocusID": @0, @"ModuleIRFilterID": @0, @"ModuleBuildNumberString": @"1",
              @"ModuleSerialNumberString": name, @"SensorSerialNumberString": name, @"SensorDieSerialNumberString": name,
              @"SensorWidth": about[@"SensorWidth"], @"SensorHeight": about[@"SensorHeight"] };
}
- (NSDictionary *)dimensions { return @{ @"width": about[@"SensorWidth"], @"height": about[@"SensorHeight"] }; }
- (NSDictionary *)rawPool {
    NSDictionary *kind = self.kind;
    return @{ @"MinimumBufferCount": @4, @"Width": kind[@"SensorWidth"], @"Height": kind[@"SensorHeight"], @"BytesPerRowAlignment": @64, @"PlaneAlignment": @4096,
              @"PixelFormatType": @(RAW_BUFFER) };
}
- (NSDictionary *)colors {
    NSMutableDictionary *all = [NSMutableDictionary dictionary];
    for (NSString *name in @[ @"PrimaryScaler", @"SecondaryScaler", @"IntermediateTap", @"StillImage", @"StillImageIntermediateTap", @"StillImageRaw", @"Raw", @"ProResRaw", @"HueMap" ]) {
        NSDictionary *output = dictionary(outputs[name]);
        all[name] = color_of((uint32_t)number(output[@"PixelFormat"], PICTURE_420F), number(output[@"Width"], 1280), number(output[@"Height"], 720),
                             number(output[@"ColorSpace"] ?: values[@"ColorSpace"], 0));
    }
    return all;
}
- (NSDictionary *)rectangles {   /* in the pixels of the output; an empty answer costs the stream all its formats */
    NSDictionary *kind = self.kind, *output = dictionary(outputs[@"PrimaryScaler"]);
    int width = number(output[@"Width"], 0), height = number(output[@"Height"], 0);
    if (width <= 0 || height <= 0) width = number(kind[@"FESWidth"] ?: kind[@"SensorWidth"], 0), height = number(kind[@"FESHeight"] ?: kind[@"SensorHeight"], 0);
    NSDictionary *all = @{ @"X": @0.0, @"Y": @0.0, @"Width": @(width * 1.0), @"Height": @(height * 1.0) };
    return @{ @"PrimaryScaler": all, @"SecondaryScaler": all, @"StillImage": all, @"IntermediateTap": all };
}
- (OSStatus)copy:(NSString *)key to:(CFTypeRef *)out {
    os_unfair_lock_lock(&lock);
    OSStatus rc = invalid ? ErrorInvalidated : noErr;
    id value = nil;
    if (!rc) {
        NSDictionary *known = properties_of(self)[key];
        value = [known[@"ReadWriteStatus"] isEqualToString:@"ReadOnly"] || [key isEqualToString:@"VideoOutputConfigurations"] ? nil : values[key];
        if ([key isEqualToString:@"SupportedPropertiesDictionary"]) value = properties_of(self);
        else if (!value && known) {
#define ANSWER(name, type, access, answer) if (!value && [key isEqualToString:name]) value = answer;
            EVERY_STREAM_PROPERTY(ANSWER)
#undef ANSWER
        } else if (!value) rc = ErrorNotSupported;
    }
    os_unfair_lock_unlock(&lock);
    if (rc == ErrorNotSupported) unexpected("stream, read", key);
    if (!rc) *out = value ? CFBridgingRetain(value) : NULL;
    return rc;
}
- (OSStatus)set:(NSString *)key to:(id)value {
    NSString *line = nil;
    __attribute__((objc_precise_lifetime, unused)) id old;   /* let go of after the lock: a handler's block may hold anything */
    os_unfair_lock_lock(&lock);
    if (invalid) {
        os_unfair_lock_unlock(&lock);
        return ErrorInvalidated;
    }
    if ([key isEqualToString:@"VideoOutputConfigurations"]) {
        old = outputs;
        outputs = dictionary(value) ? merged_outputs(outputs, value) : default_outputs();
        NSMutableString *all = [NSMutableString string];
        for (NSString *name in pixel_outputs()) {
            NSDictionary *o = dictionary(outputs[name]);
            if (o[@"Width"]) [all appendFormat:@" %@ %@x%@ %@%s", name, o[@"Width"], o[@"Height"], text4((uint32_t)number(o[@"PixelFormat"], 0)), pool_of(o[@"BufferPool"]) ? " pool" : ""];
        }
        line = all;
    } else if ([key hasPrefix:@"StillImageCaptureNow"]) {
        [stills addObject:dictionary(value) ?: @{}];
        line = [value description] ?: @"";
    } else if ([key isEqualToString:@"FocusNow"] || [key isEqualToString:@"AutoFocusNow"] || [key isEqualToString:@"ContinuousAutoFocusNow"] || [key isEqualToString:@"LockAFNow"] || [key isEqualToString:@"ManualFocusNow"]) {
        NSDictionary *how = dictionary(value);
        /* A tap: CMCapture sends LockAFNow, the window, and FocusNow, the last only when the camera also has AutoFocusNow, which it does not use then. */
        if ([key isEqualToString:@"FocusNow"] || [key isEqualToString:@"AutoFocusNow"]) search = true, place = -1, held = number(how[@"LockAfterFocus"], 0), command = number(how[@"CommandID"], 0);
        else if ([key isEqualToString:@"ManualFocusNow"]) search = false, held = true, place = number(value, -1);
        else held = [key isEqualToString:@"LockAFNow"];
        line = [[value description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"";
    } else {
        old = values[key];
        values[key] = value;
        if ([key isEqualToString:@"FormatIndex"]) line = [NSString stringWithFormat:@"%@ %@", value, [[self.kind description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "]];
        else if ([key hasSuffix:@"FrameRate"] || [key isEqualToString:@"TorchLevel"] || [key isEqualToString:@"ZoomFactor"] || [key isEqualToString:@"VideoRecordingInProgress"]) line = [value description];
        else if ([key isEqualToString:@"VideoOutputsEnabled"]) line = [[value description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
        else if ([key isEqualToString:@"VideoOutputHandlers"] || [key isEqualToString:@"BufferPoolsByOutput"]) line = [[dictionary(value) allKeys] componentsJoinedByString:@" "];
    }
    os_unfair_lock_unlock(&lock);
    if (line) camera_log("%s: %s = %s", [about[@"Name"] UTF8String], key.UTF8String, line.UTF8String);
    else if (!stream_properties()[key]) unexpected("stream, set", key);
    if ([key isEqualToString:@"TorchLevel"] && lit_side(self) && !lamp_torch([value respondsToSelector:@selector(floatValue)] ? [value floatValue] : 0)) return ErrorNotSupported;
    return noErr;
}
@end
/* Whether this photo is to be lit; locked. */
static bool wants_light(CameraStream *s, NSDictionary *still) { return lit_side(s) && [still[@"FlashMode"] ?: s->values[@"FlashMode"] isEqual:@"ForceFlashOn"]; }

/* --- frames --- */
/* busy: the search for the focus goes on; place, sharp: where the lens is, 0 to 255, and what it sees there. beside: where the tele camera looks; scale 0: not known. dark: enough for
 * iOS to want the light; stills: whether those that want it have to wait, or this is their frame, or there is none for them. */
typedef struct { PictureSource picture; bool there; int camera; uint64_t number; uint64_t exposure; CMTime time; PictureLook look; bool busy; uint32_t place; float sharp; AlignPlace beside; bool dark; enum { StillsWait, StillsLit, StillsUnlit } stills; } Frame;

/* CMCapture adds to this dictionary in place, so it has to be a mutable one. */
static NSMutableDictionary *frame_metadata(CameraStream *s, NSDictionary *kind, double rate, CMTime time, uint64_t n, const Frame *frame, CVPixelBufferRef buffer, bool near) {
    NSMutableDictionary *(^whole)(void) = ^{ return [@{ @"X": @0.0, @"Y": @0.0, @"Width": @1.0, @"Height": @1.0 } mutableCopy]; };
    const uint64_t exposure = frame && frame->there ? frame->exposure : 0;
    double lines = MIN(exposure / 16., 5214.), gain = exposure ? exposure / 16. / lines : 1;
    NSMutableDictionary *all = [@{ @"PortType": s->about[@"PortType"], @"SensorID": s->about[@"SensorID"], @"RawSensorWidth": kind[@"SensorWidth"], @"RawSensorHeight": kind[@"SensorHeight"],
               @"QuadraBinningFactor": @1, @"FinalCropRect": whole(), @"TotalSensorCropRect": whole(),
               @"ValidBufferRect": [@{ @"X": @0, @"Y": @0, @"Width": @(CVPixelBufferGetWidth(buffer)), @"Height": @(CVPixelBufferGetHeight(buffer)) } mutableCopy],
               @"ExposureTime": @(exposure ? lines * 6.4e-6 : 1 / 30.), @"CurrentFrameRate": @(rate), @"Gain": @(gain), @"NormalizedSNR": frame && frame->dark ? @10.0 : @25.0, @"LuxLevel": @500,
               @"FocalLenIn35mmFilm": s->about[@"Focal35"], @"Timestamp": @((int64_t)(CMTimeGetSeconds(time) * 1e9)), @"FrameCount": @(n), @"AEStable": @YES, @"AWBStable": @YES } mutableCopy];
    /* CMCapture takes a search as ended with a frame that has the number of its request and a status other than 2, and looks at neither without the sums. */
    const bool busy = frame && frame->busy;
    NSNumber *place = @(frame && frame->there ? frame->place : 128), *sum = @((int64_t)(frame ? frame->sharp : 0));
    NSMutableArray *sums = [NSMutableArray arrayWithCapacity:16];
    for (int i = 0; i < 16; i++) [sums addObject:sum];
    all[@"FocusPosition"] = all[@"CurrentFocusPosition"] = all[@"LogicalFocusLensPosition"] = place;
    all[@"AFStable"] = @(!busy), all[@"AFStatus"] = busy ? @2 : @1, all[@"FocusingMethod"] = @0, all[@"FocusPeakSumArray"] = sums;
    const int taken = frame ? s->told : s->taken;
    if (taken) all[@"FocusNowCommandID"] = @(taken);
    /* The zoom that is already in the picture; iOS crops the rest. */
    if (near) all[@"ZoomFactor"] = all[@"SecondaryScalerZoomFactor"] = @2.0;
    return all;
}

/* The phone's cameras, as the kernel counts them (package/CameraHw.h), and which one a stream should show now. */
enum { Ultrawide, Tele, Main, Front, Cameras, NoCamera = -1 };
#define TELE_WIDTH 2048u      /* of its picture at half the size */
static NSArray *cameras_of(CameraStream *s) { NSArray *a = s->about[@"Cameras"]; return [a isKindOfClass:NSArray.class] ? a : @[]; }
static double zoom_of(CameraStream *s) {
    os_unfair_lock_lock(&s->lock);
    double zoom = [s->values[@"ZoomFactor"] ?: @1 doubleValue];
    os_unfair_lock_unlock(&s->lock);
    return zoom;
}
static int camera_for(CameraStream *s, int now, const bool broken[Cameras]) {
    const double zoom = zoom_of(s);
    /* The app comes to 2 slowly at the end: the last steps are the time the other camera needs to start. */
    if (number(s->about[@"Tele"], 0) && !broken[Tele] && zoom >= (now == Tele ? 1.9 : 1.95)) return Tele;
    for (id c in cameras_of(s)) if (number(c, NoCamera) >= 0 && number(c, NoCamera) < Cameras && !broken[number(c, 0)]) return number(c, 0);
    return NoCamera;
}


/* The picture processor makes the preview's pictures, if there is one and it can: not a photo, which has more pixels than the frame, and not while it
 * starts. Only hand_over()'s queue comes here. */
static struct { uint64_t fed, pictures, refused; bool did; } processor;
static bool processor_draw(const PictureTarget *t, const Frame *frame, PictureView view) {
    const PictureSource *in = &frame->picture;
    PicturePart part;
    if (!service.drawing || (t->format != PICTURE_420F && t->format != PICTURE_420V) || !picture_part(in, view, t->width, t->height, &part)) return false;
    if ((size_t)in->width * in->height * 2 > ASTEROIDS_CAMERA_DRAW_MOST || service.room < ASTEROIDS_CAMERA_DRAW_MOST) return false;
    const dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    if (processor.fed != frame->number) {
        const uint32_t step = (in->height / 8 + 2) & ~1u;
        const PictureLook *look = &frame->look;
        dispatch_apply(8, queue, ^(size_t i) { picture_feed(in, look, (uint16_t *)(void *)service.drawing, MIN((uint32_t)i * step, in->height), MIN(((uint32_t)i + 1) * step, in->height)); });
        processor.fed = frame->number;
    }
    struct asteroids_camera_drawing ask = { in->width, in->height, part.left, part.top, part.across, part.down, t->width, t->height, 1, PICTURE_APART, { { 0 } }, { 0 }, 0 };
    picture_matrix(t, ask.matrix, ask.add);
    uint64_t out[4] = { 0 };
    uint32_t count = 4;
    const kern_return_t rc = IOConnectCallMethod(service.port, AppleCameraDraw, NULL, 0, &ask, sizeof(ask), out, &count, NULL, NULL);
    const bool ok = !rc && count == 4 && out[2] >= t->width && out[0] + out[2] * t->height <= service.room && out[1] + out[2] * (t->height / 2) <= service.room;
    if (!ok) {
        if ((processor.refused++ % 300) == 0) camera_log("picture processor: 0x%x, %llu refused so far, %llu made", rc, processor.refused, processor.pictures);
        return false;
    }
    const uint64_t *from = out;
    const uint32_t step = (t->height / 8 + 2) & ~1u;
    dispatch_apply(8, queue, ^(size_t part) {
        for (uint32_t i = 0; i < 2; i++) for (uint32_t y = (uint32_t)part * step >> i; y < MIN(((uint32_t)part + 1) * step, t->height) >> i; y++)
            memcpy(t->plane[i] + y * t->stride[i], service.drawing + from[i] + y * from[2], t->width);
    });
    processor.pictures++;
    return true;
}

static bool draw(CVPixelBufferRef buffer, const Frame *frame, bool picture, PictureView view) {
    static uint16_t curve[1024];
    static dispatch_once_t once;
    dispatch_once(&once, ^{ picture_curve(curve); });
    PictureTarget t = { .format = CVPixelBufferGetPixelFormatType(buffer), .width = (uint32_t)CVPixelBufferGetWidth(buffer), .height = (uint32_t)CVPixelBufferGetHeight(buffer) };
    bool bgra = t.format == PICTURE_BGRA, ten = t.format == PICTURE_X420 || t.format == PICTURE_XF20;
    if (!picture_supported(t.format) || t.width > PICTURE_MAX_WIDTH || CVPixelBufferGetPlaneCount(buffer) != (bgra ? 0 : 2) || CVPixelBufferLockBaseAddress(buffer, 0)) return false;
    t.matrix709 = t.format == PICTURE_420V && MAX(t.width, t.height) >= 960;
    if (bgra) t.plane[0] = CVPixelBufferGetBaseAddress(buffer), t.stride[0] = CVPixelBufferGetBytesPerRow(buffer);
    else for (size_t i = 0; i < 2; i++) t.plane[i] = CVPixelBufferGetBaseAddressOfPlane(buffer, i), t.stride[i] = CVPixelBufferGetBytesPerRowOfPlane(buffer, i);
    bool ok = t.plane[0] && (bgra || t.plane[1]) && t.stride[0] >= (size_t)t.width * (bgra ? 4 : ten ? 2 : 1);
    processor.did = ok && picture && frame->there && processor_draw(&t, frame, view);
    if (processor.did) ;
    else if (ok && picture && frame->there) {
        const PictureTarget *target = &t;
        uint32_t parts = 8, step = (t.height / parts + 2) & ~1u;
        dispatch_apply(parts, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t i) {
            uint32_t from = (uint32_t)i * step;
            if (from < target->height) picture_rows(&frame->picture, &frame->look, view, curve, target, from, MIN(from + step, target->height));
        });
    } else if (ok) picture_plain(&t);
    CVPixelBufferUnlockBaseAddress(buffer, 0);
    return ok;
}

static CMSampleBufferRef sample_of(CVPixelBufferRef buffer, CMTime time, double rate, NSDictionary *metadata) CF_RETURNS_RETAINED;
static CMSampleBufferRef sample_of(CVPixelBufferRef buffer, CMTime time, double rate, NSDictionary *metadata) {
    CMVideoFormatDescriptionRef format = NULL;
    CMSampleBufferRef sample = NULL;
    if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, buffer, &format)) return NULL;
    CMSampleTimingInfo timing = { CMTimeMakeWithSeconds(1 / rate, 60000), time, kCMTimeInvalid };
    CMSampleBufferCreateForImageBuffer(NULL, buffer, true, NULL, NULL, format, &timing, &sample);
    CFRelease(format);
    if (sample) CMSetAttachment(sample, CFSTR("MetadataDictionary"), (__bridge CFTypeRef)metadata, kCMAttachmentMode_ShouldPropagate);
    return sample;
}

/* The same picture in a second buffer: a video takes one for the screen and one for the file. */
static bool copied(CVPixelBufferRef from, CVPixelBufferRef to) {
    size_t planes = CVPixelBufferGetPlaneCount(to);
    if (planes != 2 || CVPixelBufferGetPlaneCount(from) != planes || CVPixelBufferGetPixelFormatType(from) != CVPixelBufferGetPixelFormatType(to) ||
        CVPixelBufferGetWidth(from) != CVPixelBufferGetWidth(to) || CVPixelBufferGetHeight(from) != CVPixelBufferGetHeight(to)) return false;
    for (size_t i = 0; i < planes; i++)
        if (CVPixelBufferGetBytesPerRowOfPlane(from, i) != CVPixelBufferGetBytesPerRowOfPlane(to, i) || CVPixelBufferGetHeightOfPlane(from, i) != CVPixelBufferGetHeightOfPlane(to, i)) return false;
    if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly)) return false;
    bool ok = !CVPixelBufferLockBaseAddress(to, 0);
    for (size_t i = 0; ok && i < planes; i++) {
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(to, i), rows = CVPixelBufferGetHeightOfPlane(to, i), step = rows / 4 + 1;
        const uint8_t *in = CVPixelBufferGetBaseAddressOfPlane(from, i);
        uint8_t *out = CVPixelBufferGetBaseAddressOfPlane(to, i);
        dispatch_apply(4, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t k) {
            if (k * step < rows) memcpy(out + k * step * stride, in + k * step * stride, MIN(step, rows - k * step) * stride);
        });
    }
    if (ok) CVPixelBufferUnlockBaseAddress(to, 0);
    CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
    return ok;
}

/* Once a stream has stopped, iOS puts away what its pictures go to, and a late one ends cameracaptured. So a picture is handed over only in the run it
 * was drawn for, and the stop waits for one that is on its way. */
static _Thread_local bool giving_here;
static bool give(CameraStream *s, uint32_t run) {
    os_unfair_lock_lock(&s->lock);
    const bool ok = s->running && !s->invalid && s->runs == run;
    s->giving = giving_here = ok;
    os_unfair_lock_unlock(&s->lock);
    return ok;
}
static void given(CameraStream *s) {
    os_unfair_lock_lock(&s->lock);
    s->giving = giving_here = false;
    os_unfair_lock_unlock(&s->lock);
}
static void wait_for_given(CameraStream *s) {
    /* It takes less than a millisecond. A receiver that waits for whoever stops the stream must not keep both here for ever. */
    for (int left = giving_here ? 0 : 2000; left > 0; left--) {
        os_unfair_lock_lock(&s->lock);
        const bool still = s->giving;
        os_unfair_lock_unlock(&s->lock);
        if (!still) return;
        if (left == 1) camera_log("%s: stopped while a picture is still being taken", [s->about[@"Name"] UTF8String]);
        usleep(500);
    }
}

/* For one output of one stream. still: the options of StillImageCaptureNow; *made: this frame's last picture for this stream, retained. */
static bool deliver(CameraStream *s, uint32_t run, NSString *name, NSDictionary *handlers, NSDictionary *output, CVPixelBufferPoolRef pool, CMBufferQueueRef queue,
                    NSDictionary *kind, double rate, const Frame *frame, NSDictionary *still, CVPixelBufferRef *made) {
    CVPixelBufferRef buffer = NULL;
    CVReturn rc = kCVReturnError;
    if (pool && still) rc = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &buffer);
    else if (pool) {
        /* A slow receiver gets fewer frames, not more memory: cameracaptured has a limit. */
        int most = MIN(MAX(number(((__bridge NSDictionary *)CVPixelBufferPoolGetAttributes(pool))[(__bridge id)kCVPixelBufferPoolMinimumBufferCountKey], 0), 4), 6);
        rc = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, (__bridge CFDictionaryRef)@{ (__bridge id)kCVPixelBufferPoolAllocationThresholdKey: @(most) }, &buffer);
        if (rc && (s->dropped++ % 300) == 0) camera_log("%s: no buffer for %s: %d, %llu so far", [s->about[@"Name"] UTF8String], name.UTF8String, rc, s->dropped);
    } else if (!still && (s->waited++ % 300) == 0) camera_log("%s: %s has no pool yet", [s->about[@"Name"] UTF8String], name.UTF8String);
    if (rc && still) {
        int format = number(output[@"PixelFormat"], PICTURE_420F), width = number(output[@"Width"], 4032), height = number(output[@"Height"], 3024);
        NSDictionary *attributes = @{ (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (__bridge id)kCVPixelBufferMetalCompatibilityKey: @YES };
        rc = CVPixelBufferCreate(NULL, (size_t)width, (size_t)height, picture_supported((uint32_t)format) ? (uint32_t)format : PICTURE_420F, (__bridge CFDictionaryRef)attributes, &buffer);
    }
    if (rc || !buffer) return false;
    uint64_t began = mach_absolute_time();
    uint32_t format = CVPixelBufferGetPixelFormatType(buffer);
    int width = (int)CVPixelBufferGetWidth(buffer), height = (int)CVPixelBufferGetHeight(buffer);
    bool again = *made && copied(*made, buffer);
    PictureView view = PICTURE_ALL;
    if (frame->camera == Ultrawide) view.zoom = (float)[s->about[@"Zoom"] doubleValue];
    else if (frame->camera == Main && frame->beside.scale > 0 && s->about[@"Tele"]) view = align_view(frame->beside, (float)zoom_of(s), frame->picture.width, TELE_WIDTH);
    bool ok = again || draw(buffer, frame, cameras_of(s).count && (number(cameras_of(s)[0], 0) == Front) == (frame->camera == Front), view);
    if (!ok) {
        static bool said;
        if (!said) said = true, camera_log("%s: %s wants %s %dx%d", [s->about[@"Name"] UTF8String], name.UTF8String, text4(format).UTF8String, width, height);
        CVPixelBufferRelease(buffer);
        return false;
    }
    uint64_t drawn = mach_absolute_time();
    CVBufferSetAttachments(buffer, (__bridge CFDictionaryRef)color_of(format, width, height, number(output[@"ColorSpace"], 0)), kCVAttachmentMode_ShouldPropagate);
    NSMutableDictionary *metadata = frame_metadata(s, kind, rate, frame->time, s->sent + 1, frame, buffer, frame->there && frame->camera == Tele && s->about[@"Tele"]);
    for (NSString *key in @[ @"SettingsID", @"CaptureSettingsID", @"StillImageCaptureType", @"CaptureType" ]) if (still[key]) metadata[key] = still[key];
    os_unfair_lock_lock(&s->lock);
    const bool lit = still && frame->stills == StillsLit && wants_light(s, still);
    os_unfair_lock_unlock(&s->lock);
    if (lit) metadata[@"GlobalShutterFlag"] = @1;       /* CMCapture's Exif then says that the flash fired */
    CVBufferSetAttachment(buffer, CFSTR("MetadataDictionary"), (__bridge CFTypeRef)metadata, kCVAttachmentMode_ShouldPropagate);
    PixelHandler pixels = handlers[@"PixelBufferHandler"];
    SampleHandler samples = handlers[@"SampleBufferHandler"] ?: handlers[@"DataBufferHandler"];
    if (!give(s, run)) {
        CVPixelBufferRelease(buffer);
        return false;
    }
    if (pixels) pixels(buffer, frame->time);
    else {
        CMSampleBufferRef sample = sample_of(buffer, frame->time, rate, metadata);
        if (sample && samples) samples(sample);
        else if (sample && queue) CMBufferQueueEnqueue(queue, sample);
        if (sample) CFRelease(sample);
    }
    given(s);
    uint64_t n = ++s->sent;
    if (still || n < 4 || n % 150 == 0) {
        mach_timebase_info_data_t base;
        mach_timebase_info(&base);
        double ms = (double)base.numer / base.denom / 1e6;
        camera_log("%s: frame %llu to %s, %s %dx%d%s, %s in %.1f ms, taken in %.1f ms, exposure %llu, gains %.0f %.0f, lift %.2f", [s->about[@"Name"] UTF8String], n, name.UTF8String,
                   text4(format).UTF8String, width, height, still ? ", still" : "", again ? "copied" : processor.did ? "made by the processor" : "drawn", (drawn - began) * ms, (mach_absolute_time() - drawn) * ms, frame->exposure, frame->look.red, frame->look.blue, frame->look.lift);
    }
    if (*made) CVPixelBufferRelease(*made);
    *made = buffer;
    return true;
}

/* Drawing the preview takes all the processor's cores at the highest priority for half of the time, and the software that compresses a photo only gets
 * the rest: until the file is finished, the preview gets every third frame. Not for longer than this: a photo can fail. */
#ifndef PHOTO_MOST
#define PHOTO_MOST 8.0
#endif
static double seconds_since(uint64_t then);
static struct {
    os_unfair_lock lock;
    unsigned waiting;
    uint64_t last;
} photos = { .lock = OS_UNFAIR_LOCK_INIT };
static bool photo_waits(void) {
    os_unfair_lock_lock(&photos.lock);
    if (photos.waiting && seconds_since(photos.last) > PHOTO_MOST) photos.waiting = 0;
    const bool waits = photos.waiting;
    os_unfair_lock_unlock(&photos.lock);
    return waits;
}
static void photo_begun(void) {
    os_unfair_lock_lock(&photos.lock);
    photos.waiting++, photos.last = mach_absolute_time();
    os_unfair_lock_unlock(&photos.lock);
}
void camera_photo_done(void) {
    os_unfair_lock_lock(&photos.lock);
    if (photos.waiting) photos.waiting--;
    os_unfair_lock_unlock(&photos.lock);
}
double camera_photo_age(void) {
    os_unfair_lock_lock(&photos.lock);
    const uint64_t last = photos.last;
    os_unfair_lock_unlock(&photos.lock);
    return last ? seconds_since(last) : 0;
}

static void deliver_all(CameraStream *s, const Frame *frame) {
    const bool waits = photo_waits();
    os_unfair_lock_lock(&s->lock);
    bool active = s->running && !s->invalid;
    const uint32_t run = s->runs;
    NSDictionary *outputs = s->outputs, *handlers = dictionary(s->values[@"VideoOutputHandlers"]), *enabled = dictionary(s->values[@"VideoOutputsEnabled"]);
    NSDictionary *pools = dictionary(s->values[@"BufferPoolsByOutput"]), *kind = s.kind;
    id queue = s->values[@"StillImageBufferQueue"];
    double rate = MIN([s->values[@"MaximumFrameRate"] ?: @30 doubleValue], [s->values[@"MaximumAllowedFrameRate"] ?: @60 doubleValue]);
    rate = MIN(MAX(rate, 1), 30);
    NSIndexSet *ready = !active ? nil : [s->stills indexesOfObjectsPassingTest:^BOOL(NSDictionary *still, __unused NSUInteger i, __unused BOOL *stop) {
        return frame->stills != StillsWait || !wants_light(s, still);
    }];
    NSArray *stills = ready.count ? [s->stills objectsAtIndexes:ready] : @[];
    if (ready.count) [s->stills removeObjectsAtIndexes:ready];
    /* The camera gives 30 frames a second; a stream with a lower rate gets those that keep to it. */
    bool due = !CMTIME_IS_VALID(s->last) || CMTimeGetSeconds(CMTimeSubtract(frame->time, s->last)) > .95 / rate - .005;
    if (due && !stills.count && waits && ++s->spared % 3) due = false;
    if (active && due) s->last = frame->time;
    os_unfair_lock_unlock(&s->lock);
    if (!active) return;
    CVPixelBufferPoolRef (^pool)(NSString *) = ^(NSString *name) { return pool_of(pools[name]) ?: pool_of(dictionary(outputs[name])[@"BufferPool"]); };
    CVPixelBufferRef made = NULL;
    if (due) for (NSString *name in @[ @"PrimaryScaler", @"SecondaryScaler", @"IntermediateTap" ]) {
        NSDictionary *h = dictionary(handlers[name]);
        if (!h.count || (enabled.count && !number(enabled[name], 0))) continue;
        os_unfair_lock_lock(&s->lock);
        active = s->running && !s->invalid;
        os_unfair_lock_unlock(&s->lock);
        if (active) deliver(s, run, name, h, dictionary(outputs[name]), pool(name), NULL, kind, rate, frame, nil, &made);
    }
    for (NSDictionary *options in stills) {
        NSDictionary *h = dictionary(handlers[@"StillImage"]);
        photo_begun();      /* before iOS has it */
        if (!deliver(s, run, @"StillImage", h, dictionary(outputs[@"StillImage"]), pool(@"StillImage"), (__bridge CMBufferQueueRef)queue, kind, rate, frame, options, &made))
            camera_photo_done(), camera_log("%s: a still was lost", [s->about[@"Name"] UTF8String]);
    }
    if (made) CVPixelBufferRelease(made);
}

/* A frame is drawn and handed over while the thread below already makes the next one ready: one after the other took longer than a frame lasts. One is on its
 * way at a time. The picture in it is the older of the two in Calm, which the next frame only reads; whoever takes that memory away, or writes to it, waits. */
static struct {
    dispatch_queue_t queue;
    dispatch_semaphore_t idle;
} way;
static void way_wait(void) {
    dispatch_semaphore_wait(way.idle, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_signal(way.idle);
}
static void hand_over(NSArray<CameraStream *> *streams, const Frame *frame) {
    dispatch_semaphore_wait(way.idle, DISPATCH_TIME_FOREVER);
    const Frame one = *frame;
    /* As they are now: a search that begins with the next frame has not ended with this one. */
    NSMutableArray<NSNumber *> *told = [NSMutableArray arrayWithCapacity:streams.count];
    for (CameraStream *s in streams) [told addObject:@(s->taken)];
    dispatch_async(way.queue, ^{
        @autoreleasepool {
            [streams enumerateObjectsUsingBlock:^(CameraStream *s, NSUInteger i, __unused BOOL *stop) { s->told = told[i].intValue, deliver_all(s, &one); }];
        }
        dispatch_semaphore_signal(way.idle);
    });
    if (one.there && !one.picture.calm) way_wait();     /* it is drawn from the sensor's own frame, which is gone with the next one */
}

/* One thread for all streams: a frame, then everyone who wants it. It ends when no stream runs. */
static struct {
    os_unfair_lock lock;
    NSHashTable<CameraStream *> *streams;   /* the running ones */
    bool thread;
    uint64_t turns;
} pump = { .lock = OS_UNFAIR_LOCK_INIT };

/* The frames' running average, without most of the grain: two places for it, and the small pictures that show how far the camera moved. */
typedef struct {
    void *room;
    PictureCalm at[2];
    PictureSmall small[2];
    uint32_t now, frames;
    uint64_t exposed;
    float grainy;               /* picture_grain_seen() */
    PictureTally tally;         /* of the last frame */
    int moved[2];
} Calm;

static Calm calm_new(uint32_t width, uint32_t height) {
    Calm c = { .grainy = 1 };
    size_t values = (size_t)width * height, blocks = values / 64, cells = picture_small_values(width, height);
    if ((width | height) & 7) return c;
    c.room = malloc(2 * (values * sizeof(uint16_t) + cells * sizeof(uint16_t) + blocks));
    if (!c.room) return c;
    uint16_t *words = c.room;
    uint8_t *bytes = (uint8_t *)(words + 2 * (values + cells));
    for (uint32_t i = 0; i < 2; i++) {
        c.at[i] = (PictureCalm){ words + i * values, bytes + i * blocks };
        picture_small_at(&c.small[i], words + 2 * values + i * cells, width, height);
    }
    return c;
}

static void calm_frame(Calm *c, PictureSource *in, uint64_t exposure) {
    enum { PARTS = 8 };
    const uint32_t step = (in->height / PARTS + 7) & ~7u;
    const dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    const PictureSource source = *in;
    c->now ^= 1;
    const PictureCalm *to = &c->at[c->now], *from = &c->at[c->now ^ 1];
    PictureSmall *small = &c->small[c->now];
    uint64_t scale = c->exposed ? exposure * 256 / c->exposed : 256;
    /* Four times as bright or dark is another picture. */
    PictureStep now = { .scale = (uint32_t)scale, .first = !c->frames || scale < 64 || scale > 1024 };
    dispatch_apply(PARTS, queue, ^(size_t i) { picture_small_rows(&source, small, (uint32_t)i * step / 4, ((uint32_t)i + 1) * step / 4); });
    picture_small_rest(small);
    if (!now.first) picture_moved(small, &c->small[c->now ^ 1], now.scale, now.moved);
    picture_grain(exposure, c->grainy, now.grain);
    PictureTally tallies[PARTS] = { 0 }, *tally = tallies, all = { 0 };
    const PictureStep *how = &now;
    dispatch_apply(PARTS, queue, ^(size_t i) { picture_calm(&source, from, to, how, (uint32_t)i * step, MIN(((uint32_t)i + 1) * step, source.height), &tally[i]); });
    for (int i = 0; i < PARTS; i++) all.blocks += tallies[i].blocks, all.quiet += tallies[i].quiet, all.renewed += tallies[i].renewed;
    if (!now.first) c->grainy = picture_grain_seen(c->grainy, &all, !now.moved[0] && !now.moved[1]);
    c->tally = all, c->moved[0] = now.moved[0], c->moved[1] = now.moved[1], c->exposed = exposure, c->frames++;
    in->calm = to->calm;
}

#ifdef CAMERA_DEBUG
/* What the camera does, in numbers: every 60th frame, and how long a preview picture of it takes to make. */
static void report(const Frame *frame, uint64_t number_now, uint32_t mean, const Calm *calm, uint64_t work) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    static uint64_t number_then;
    static CMTime then;
    if (number_now < number_then) number_then = 0;
    if (number_then && number_now < number_then + 60) return;
    double seconds = number_then ? CMTimeGetSeconds(CMTimeSubtract(frame->time, then)) : 0, took = 0;
    CVPixelBufferRef buffer = NULL;
    way_wait();                 /* draw() is for one at a time */
    if (!CVPixelBufferCreate(NULL, 1440, 1080, PICTURE_420F, NULL, &buffer)) {
        CFTimeInterval before = CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock()));
        bool ok = draw(buffer, frame, true, PICTURE_ALL);
        took = ok ? CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())) - before : -1;
        CVPixelBufferRelease(buffer);
    }
    camera_log("camera %d, frame %llu, made ready in %.1f ms: %.1f a second, brightness %u, exposure %llu, red %.0f, blue %.0f, a picture in %.1f ms; moved %d %d, grain x%.2f, %u of %u blocks new", frame->camera, number_now, (double)work * base.numer / base.denom / 1e6,
               seconds > 0 ? (double)(number_now - number_then) / seconds : 0, mean, frame->exposure, frame->look.red, frame->look.blue, took * 1000,
               calm->moved[0], calm->moved[1], calm->grainy, calm->tally.renewed, calm->tally.blocks);
    number_then = number_now, then = frame->time;
}
#endif

/* What the thread knows of the camera that runs. */
typedef struct {
    int camera;                 /* NoCamera: none */
    uint32_t width, height, line, step, stride, order;
    bool turned, large;
    uint8_t *half;              /* a large sensor's frame at half the size */
    uint64_t since;             /* started, until the first frame came */
    Calm calm;
    bool level;                 /* the last look at the exposure left it as it was; a search waits for that, */
    uint32_t asked;             /* but only so many frames, counted here from the one it was asked for */
    uint32_t frames;
    uint32_t aimed;             /* where the lens was sent last */
    bool wanted;                /* iOS asked for this search, */
    uint32_t waits;             /* or for how many frames one has gone on that nobody asked for */
    FocusWindow window;         /* what is to be sharp */
    bool begun;
} Running;
static void running_end(Running *r) {
    way_wait();
    free(r->calm.room), free(r->half);
    *r = (Running){ .camera = NoCamera };
}
static bool running_start(Running *r, int camera, uint64_t exposure, uint32_t focus) {
    uint64_t in[3] = { (uint64_t)camera, exposure, focus }, start[5] = { 0 };
    uint32_t count = 5;
    const bool other = r->camera != NoCamera;       /* it runs until the new one takes its place */
    running_end(r);
    kern_return_t rc = service_port() ? IOConnectCallScalarMethod(service.port, AppleCameraStart, in, 3, start, &count) : kIOReturnNoDevice;
    uint64_t width = start[0], height = start[1], line = start[2], step = start[3];
    bool large = width > PICTURE_MAX_SENSOR;
    bool fits = !rc && count == 5 && width >= 1024 && width <= PICTURE_MAX_LARGE && !(width & 7) && height >= 64 && height <= 4096 && !(height & 3) && line == width / 4 * 5 &&
        step >= height * line && step <= service.size && (start[4] & 255) < 3 && (large ? step >= height * ((line + 15) & ~15ull) : !start[4]);
    camera_log("camera %d on: 0x%x, %llux%llu, %llu bytes a line, colours %llx, step 0x%llx of 0x%zx", camera, rc, width, height, line, start[4], step, service.size);
    if (!fits) {
        if (!rc || other) IOConnectCallScalarMethod(service.port, AppleCameraStop, NULL, 0, NULL, NULL);
        return false;
    }
    *r = (Running){ .camera = camera, .width = (uint32_t)width, .height = (uint32_t)height, .line = (uint32_t)line, .step = (uint32_t)step, .order = start[4] & 255, .turned = start[4] >> 8 & 1,
        .large = large, .since = mach_absolute_time(), .stride = large ? 0 : (uint32_t)line, .aimed = focus, .window = FOCUS_MIDDLE };
    if (large) r->half = malloc((size_t)picture_half_line(r->width) * (r->height / 2));
    r->calm = large ? calm_new(r->width / 2, r->height / 2) : calm_new(r->width, r->height);
    return true;
}
static PictureSource running_picture(Running *r, const uint8_t *raw) {
    if (!r->large) return (PictureSource){ raw, r->width, r->height, r->line, NULL };
    uint32_t stride = r->stride;
    if (!stride && (stride = r->stride = picture_stride(raw, r->width, r->height))) camera_log("camera %d: %u bytes from line to line", r->camera, stride);
    PictureLarge in = { raw, r->width, r->height, stride ?: (r->line + 15) & ~15u, r->order, r->turned };
    const PictureLarge *from = &in;
    uint32_t rows = r->height / 2, step = (rows / 8 + 2) & ~1u;
    uint8_t *half = r->half;
    dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t i) { picture_halve(from, half, MIN((uint32_t)i * step, rows), MIN(((uint32_t)i + 1) * step, rows)); });
    return (PictureSource){ half, r->width / 2, rows, picture_half_line(r->width), NULL };
}
static double seconds_since(uint64_t then) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return (double)(mach_absolute_time() - then) * base.numer / base.denom / 1e9;
}

/* --- focus --- */
/* The part of the picture iOS wants sharp, in thousandths of what the stream's camera shows; the tele camera shows the middle half of it. */
static FocusWindow window_of(id value, bool near) {
    FocusWindow w = { 1000, 1000, 0, 0 };
    if ([value isKindOfClass:NSArray.class]) for (id one in value) {
        NSDictionary *d = dictionary(one);
        int left = number(d[@"hStart"], -1), top = number(d[@"vStart"], -1), width = number(d[@"width"], 0), height = number(d[@"height"], 0);
        if (left < 0 || top < 0 || width <= 0 || height <= 0 || left + width > 1000 || top + height > 1000 || !number(d[@"weight"], 1)) continue;
        w.left = MIN(w.left, (uint32_t)left), w.top = MIN(w.top, (uint32_t)top), w.right = MAX(w.right, (uint32_t)(left + width)), w.bottom = MAX(w.bottom, (uint32_t)(top + height));
    }
    if (w.right <= w.left || w.bottom <= w.top) return FOCUS_MIDDLE;
    if (near) {
        uint32_t *at[] = { &w.left, &w.top, &w.right, &w.bottom };
        for (int i = 0; i < 4; i++) *at[i] = *at[i] < 250 ? 0 : *at[i] > 750 ? 1000 : *at[i] * 2 - 500;
        if (w.right < w.left + 60 || w.bottom < w.top + 60) return FOCUS_MIDDLE;
    }
    return w;
}
/* lens: AppleCameraNext's word about it. streams[chosen] is the one whose camera this is. */
static void focus_turn(Focus *f, Running *run, Frame *frame, uint64_t lens, NSArray<CameraStream *> *streams, CameraStream *chosen) {
    const bool there = (lens & 0xffff) != ASTEROIDS_CAMERA_NO_LENS;
    bool search = false, held = false;
    int place = -1;
    id window = nil;
    for (CameraStream *s in streams) {
        os_unfair_lock_lock(&s->lock);
        if (s == chosen) search = s->search, held = s->held, place = s->place, window = s->values[@"AFWindowParams"];
        s->search = false, s->place = -1, s->taken = s->command;
        os_unfair_lock_unlock(&s->lock);
    }
    run->frames++;
    frame->place = 128;
    if (!there) return;
    if (search || place >= 0) run->wanted = true, f->pause = FOCUS_PAUSE;
    if (place >= 0) focus_go(f, focus_of_told(place)), run->begun = true, run->asked = 0;
    else if (search || !run->begun || run->asked) {
        run->asked++;
        if (run->level || run->asked > 30) focus_search(f, !f->found), run->begun = true, run->asked = 0;
    }
    f->held = held;
    /* Once every other frame is enough to watch. */
    if (run->begun && (focus_busy(f) || (run->frames & 1))) {
        const bool moved = lens & ASTEROIDS_CAMERA_LENS_MOVED;
        const FocusWindow w = run->window = window_of(window, frame->camera == Tele);
        FocusSharp sharp = moved ? (FocusSharp){ 0, 0, 0, 0, 0, 0, 0 } : focus_sharp(&frame->picture, w);
        /* What is there, and not the exposure, which changes as soon as a search is over: that is no reason for the next one. */
        __unused const float light = sharp.light;
        if (frame->exposure) sharp.light *= 256000.f / (float)frame->exposure;
        __unused const FocusStep step = f->step;
        const bool ended = focus_frame(f, (uint32_t)lens & 0xffff, moved, sharp);
#ifdef CAMERA_DEBUG
        static NSMutableString *way;
        if (!way) way = [NSMutableString string];
        if (step != FocusWatches && !moved) [way appendFormat:@" %s%u:%.0f/%.0f", step == FocusWide ? "" : step == FocusNarrow ? "n" : "g", (unsigned)lens & 0xffff, sharp.coarse, sharp.fine];
        if (ended) {
            camera_log("part %u %u %u %u, light %.0f, exposure %llu:%s", w.left, w.top, w.right, w.bottom, light, frame->exposure, way.UTF8String);
            [way setString:@""];
        }
#endif
        if (ended) camera_log("camera %d, focus %s at %u, search %u%s, %u frames, light %.1f, contrast %.0f, grain %.0f", frame->camera, f->sure ? "found" : "not found", f->want, f->searches, run->wanted ? " (asked for)" : "", f->frames, sharp.light, sharp.coarse, sharp.doubt), run->wanted = false;
        if (!moved) frame->sharp = sharp.fine;
    }
    if (run->begun && f->want != run->aimed) {
        const uint64_t to = run->aimed = f->want;
        IOConnectCallScalarMethod(service.port, AppleCameraFocus, &to, 1, NULL, NULL);
    }
    /* iOS takes no photo while a search goes on: for one it did not ask for, a second is enough. */
    const bool busy = focus_busy(f) || run->asked;
    run->waits = busy ? run->waits + 1 : 0;
    frame->busy = busy && (run->wanted || run->waits <= 30), frame->place = focus_told((uint32_t)lens & 0xffff);
}

/* --- the tele camera's place in the main camera's picture (CameraAlign.h) --- */
/* It is kept from one start of cameracaptured to the next, if its sandbox lets it. */
#define ALIGN_KEY CFSTR("AsteroidsCameraAlign")
static struct {
    os_unfair_lock lock;
    AlignModel model;
    AlignPlace now, to;         /* what the pictures are shown with, and what they are to be shown with; scale 0: nothing is known yet */
    bool shown;                 /* the main camera's pictures are */
    uint64_t turn;              /* counts the comparisons that were begun */
    bool busy;
} align = { .lock = OS_UNFAIR_LOCK_INIT, .model = { .unsure = { .05f * .05f, 0, .1f * .1f }, .scale = 2 } };
/* The last picture of the main camera, for the first good one of the tele camera. */
typedef struct { uint16_t *cells; uint32_t width, height; AlignWhen when; FocusWindow window; } AlignLeft;
static AlignWhen align_when(const Focus *f) { return (AlignWhen){ f->want, f->sure && !focus_busy(f), CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())) }; }

static void align_load(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSArray *kept = CFBridgingRelease(CFPreferencesCopyAppValue(ALIGN_KEY, kCFPreferencesCurrentApplication));
        double all[ALIGN_KEPT];
        bool ok = [kept isKindOfClass:NSArray.class] && kept.count == ALIGN_KEPT;
        for (NSUInteger i = 0; ok && i < ALIGN_KEPT; i++) if ((ok = [kept[i] isKindOfClass:NSNumber.class])) all[i] = [kept[i] doubleValue];
        os_unfair_lock_lock(&align.lock);
        ok = ok && align_again(&align.model, all);
        if (ok) align.now = align.to = align_expect(&align.model, (AlignWhen){ .sure = false });
        const uint32_t seen = align.model.seen;
        os_unfair_lock_unlock(&align.lock);
        camera_log("1x beside 2x: %s, %u switches", ok ? "kept" : kept ? "kept, but not usable" : "nothing kept", seen);
    });
}
static void align_save(const AlignModel *m) {
    double all[ALIGN_KEPT];
    align_kept(m, all);
    NSMutableArray *kept = [NSMutableArray array];
    for (int i = 0; i < ALIGN_KEPT; i++) [kept addObject:@(all[i])];
    CFPreferencesSetAppValue(ALIGN_KEY, (__bridge CFTypeRef)kept, kCFPreferencesCurrentApplication);
    static bool said;
    if (!CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication) && !said) said = true, camera_log("1x beside 2x: cannot be kept");
}
static uint16_t *align_copy(const Calm *c, uint32_t width, uint32_t height) {
    const size_t bytes = picture_small_values(width, height) * sizeof(uint16_t);
    uint16_t *to = malloc(bytes);
    if (to) memcpy(to, c->small[c->now].cells[0], bytes);
    return to;
}
/* Between the two pictures is a tenth of a second or two: only when the phone is held still is what they differ by the cameras' doing. */
static bool align_still(const Calm *c) { return abs(c->moved[0]) <= 4 && abs(c->moved[1]) <= 4; }
static AlignLeft align_leave(const Running *r, const Focus *f) {
    AlignLeft l = { .width = r->width / 2, .height = r->height / 2, .when = align_when(f), .window = align_window(r->window) };
    if (r->camera == Main && r->calm.room && r->calm.frames >= 3 && align_still(&r->calm)) l.cells = align_copy(&r->calm, l.width, l.height);
    return l;
}
/* Takes l.cells. */
static void align_compare(AlignLeft l, const Running *r) {
    const uint32_t width = r->width / 2, height = r->height / 2;
    os_unfair_lock_lock(&align.lock);
    const bool free_now = !align.busy;
    if (free_now) align.busy = true;
    const uint64_t turn = ++align.turn;
    align.shown = false;
    os_unfair_lock_unlock(&align.lock);
    uint16_t *cells = free_now ? align_copy(&r->calm, width, height) : NULL;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (cells) {
            PictureSmall main, tele;
            picture_small_at(&main, l.cells, l.width, l.height), picture_small_at(&tele, cells, width, height);
            const uint64_t began = mach_absolute_time();
            const AlignMatch m = align_match(&main, &tele, l.window);
            os_unfair_lock_lock(&align.lock);
            const AlignPlace e = align.now;     /* what the picture was shown with */
            const bool taken = m.good && align_learn(&align.model, m.place, l.when), right = turn == align.turn;
            /* The way back starts where the tele camera really looks. */
            if (right && align.model.last.scale > 0 && m.good) {
                align.to = align.model.last;
                if (!align.shown) align.now = align.to;
            }
            const AlignModel model = align.model;
            os_unfair_lock_unlock(&align.lock);
            camera_log("1x beside 2x: %s, x%.3f turned %.2f, right %.2f%% down %.2f%%, shown x%.3f %.2f%% %.2f%%, lens %u%s, like %.2f and %.2f elsewhere, switch %u, %.0f ms", taken ? "learned" : m.good ? "left out" : "not found", m.place.scale,
                       m.place.turn * 57.2958, m.place.right * 100, m.place.down * 100, e.scale, e.right * 100, e.down * 100, l.when.lens, l.when.sure ? "" : " (not sure)", m.like, m.rival, model.seen, seconds_since(began) * 1000);
            if (m.good) align_save(&model);
        }
        free(l.cells), free(cells);
        if (free_now) { os_unfair_lock_lock(&align.lock); align.busy = false; os_unfair_lock_unlock(&align.lock); }
    });
}
/* For a picture of the main camera. While it is shown as it is, the place for the next switch follows the lens. */
static AlignPlace align_place(double zoom, const Focus *f) {
    os_unfair_lock_lock(&align.lock);
    align.shown = true;
    if (zoom <= ALIGN_FROM) {
        if (align.model.seen) align.to = align_expect(&align.model, align_when(f));
        align.now = align.to;
    } else align.now = align_ease(align.now, align.to);
    const AlignPlace p = align.now;
    os_unfair_lock_unlock(&align.lock);
    return p;
}

/* --- the rear cameras' colours beside each other (CameraTint.h) --- */
#define TINT_KEY CFSTR("AsteroidsCameraTint")
static struct { TintWhite white[Cameras]; } tints;      /* set before the first stream starts */
/* What one camera saw last, for the first good picture of the next. time: 0 is nothing. */
typedef struct { int camera; double time; bool still; float red, blue; uint64_t exposure; Tint tint; } TintSeen;
static double now_seconds(void) { return CMTimeGetSeconds(CMClockGetTime(CMClockGetHostTimeClock())); }

static void tint_white(NSDictionary *all) {
    for (int c = 0; c < Cameras; c++) {
        NSArray *points = all[[NSString stringWithFormat:@"%d", c]];
        TintWhite w = { .count = 0 };
        bool ok = [points isKindOfClass:NSArray.class] && points.count >= 2 && points.count <= 2 * TINT_LIGHTS && !(points.count & 1);
        for (NSUInteger i = 0; ok && i < points.count; i++) {
            const float v = [points[i] respondsToSelector:@selector(floatValue)] ? [points[i] floatValue] : 0;
            ok = v > .05f && v < 5;
            (i & 1 ? w.blue : w.red)[i / 2] = v;
        }
        if (ok) w.count = (uint32_t)points.count / 2;
        tints.white[c] = w;
    }
    camera_log("white: %s", tints.white[Main].count && tints.white[Tele].count && tints.white[Ultrawide].count ? "as measured by the maker" : "not known, it is learned");
}
/* As with the place (align_load): [version, then for each camera how many switches, red, blue, light]. */
static void tint_load(TintModel models[Cameras]) {
    NSArray *kept = CFBridgingRelease(CFPreferencesCopyAppValue(TINT_KEY, kCFPreferencesCurrentApplication));
    if (![kept isKindOfClass:NSArray.class] || kept.count != 1 + Cameras * TINT_KEPT) return;
    for (id v in kept) if (![v isKindOfClass:NSNumber.class]) return;
    /* What is learned is what the maker's numbers leave over: without them it is something else. */
    if ([kept[0] intValue] != TINT_VERSION * 2 + (tints.white[Main].count != 0)) return;
    for (int c = 0; c < Cameras; c++) {
        double in[TINT_KEPT];
        for (int i = 0; i < TINT_KEPT; i++) in[i] = [kept[(NSUInteger)(1 + c * TINT_KEPT + i)] doubleValue];
        if (c != Main && c != Front && tint_again(&models[c], in)) camera_log("camera %d beside the main one: red x%.3f, blue x%.3f, light x%.2f, %u switches", c, expf(models[c].rest.red), expf(models[c].rest.blue), expf(models[c].rest.light), models[c].seen);
    }
}
static void tint_save(const TintModel models[Cameras]) {
    NSMutableArray *kept = [NSMutableArray arrayWithObject:@(TINT_VERSION * 2 + (tints.white[Main].count != 0))];
    for (int c = 0; c < Cameras; c++) [kept addObjectsFromArray:@[ @(models[c].seen), @(models[c].rest.red), @(models[c].rest.blue), @(models[c].rest.light) ]];
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("asteroids.camera.tint", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(queue, ^{
        CFPreferencesSetAppValue(TINT_KEY, (__bridge CFTypeRef)kept, kCFPreferencesCurrentApplication);
        CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
    });
}
/* How much more light than the main camera each needs, before anything is learned: by the size of the pixels and the lens (1.0 um and f/1.9, 0.64 um and
 * f/2.0; the ultrawide's 1.12 um and f/2.2 come to nearly the same as the main one's). */
static const float tint_light[Cameras] = { [Ultrawide] = 0, [Tele] = 1, [Main] = 0, [Front] = 0 };
/* What the gains and the exposure of one camera are to be multiplied by for another. */
static TintShift tint_to(const TintModel models[Cameras], int from, int to, float red, float blue) {
    TintShift s = tint_between(&tints.white[from], &tints.white[to], red, blue);
    s.red += models[to].rest.red - models[from].rest.red, s.blue += models[to].rest.blue - models[from].rest.blue;
    s.light = tint_light[to] + models[to].rest.light - tint_light[from] - models[from].rest.light;
    return s;
}
/* Both have looked at the same place within a second or so. The new camera's look takes what comes of it at once, but slowly enough not to be seen as a step. */
static void tint_learned(TintModel models[Cameras], const TintSeen *left, int camera, const Tint *now, uint64_t exposure, PictureLook *look) {
    if (left->camera != Main && camera != Main) return;
    const uint64_t began = mach_absolute_time();
    const bool nearer = left->camera == Ultrawide || camera == Tele;
    TintMatch m = tint_compare(nearer ? &left->tint : now, nearer ? now : &left->tint);
    if (!nearer) m.shift.red = -m.shift.red, m.shift.blue = -m.shift.blue, m.shift.light = -m.shift.light;
    m.shift.light += exposure && left->exposure ? logf((float)exposure / (float)left->exposure) : 0;
    const TintShift told = tint_to(models, left->camera, camera, left->red, left->blue);
    const int other = camera == Main ? left->camera : camera;
    const float way = camera == Main ? -1 : 1;
    const TintShift rest = { models[other].rest.red + way * (m.shift.red - told.red), models[other].rest.blue + way * (m.shift.blue - told.blue), models[other].rest.light + way * (m.shift.light - told.light) };
    const bool taken = m.good && tint_learn(&models[other], rest);
    if (taken) {
        const TintShift next = tint_to(models, left->camera, camera, left->red, left->blue);
        look->by[0] += next.red - told.red, look->by[1] += next.blue - told.blue;
        tint_save(models);
    }
    camera_log("colours of camera %d after %d: %s, red x%.3f blue x%.3f light x%.2f, shown x%.3f x%.3f x%.2f, like %.2f, switch %u, %.1f ms", camera, left->camera, taken ? "learned" : m.good ? "left out" : "not found",
               expf(m.shift.red), expf(m.shift.blue), expf(m.shift.light), expf(told.red), expf(told.blue), expf(told.light), m.like, models[other].seen, seconds_since(began) * 1000);
}

/* The light for a photo goes out, and the camera's look is as before. */
static void shot_end(CameraFlash *shot, PictureLook *look) {
    if (shot->step == FlashNone) return;
    lamp_photo(0);
    shot->step = FlashNone;
    *look = shot->kept;
    const uint64_t exposure = picture_exposure(look);
    IOConnectCallScalarMethod(service.port, AppleCameraExpose, &exposure, 1, NULL, NULL);
}
static bool light_wanted(NSArray<CameraStream *> *streams) {
    for (CameraStream *s in streams) {
        bool wants = false;
        os_unfair_lock_lock(&s->lock);
        for (NSDictionary *still in s->stills) wants = wants || wants_light(s, still);
        os_unfair_lock_unlock(&s->lock);
        if (wants) return true;
    }
    return false;
}

static void *pump_thread(__unused void *context) {
    pthread_setname_np("asteroids.camera");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    /* A camera that failed twice is not asked again, the last resort not until it failed five times; a new thread tries once more. */
    static const int most[Cameras] = { 5, 2, 2, 2 };
    static int lost[Cameras];
    static PictureLook looks[Cameras] = { PICTURE_LOOK_FIRST, PICTURE_LOOK_FIRST, PICTURE_LOOK_FIRST, PICTURE_LOOK_FIRST };
    static Focus focus[Cameras] = { [0 ... Cameras - 1] = { .step = FocusWatches, .want = FOCUS_REST } };
    static int rear = NoCamera;     /* the last one of them */
    static uint64_t gone[Cameras];  /* when each was left */
    static double balanced[Cameras];    /* when the colours of each were looked at last */
    static TintModel models[Cameras];
    static TintSeen seen, before;       /* the last picture; the last one of the camera before this one */
    static CameraFlash shot;            /* a photo with the light */
    static bool dark;
    static dispatch_once_t kept;
    dispatch_once(&kept, ^{
        tint_load(models);
        way.queue = dispatch_queue_create("asteroids.camera.way", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        way.idle = dispatch_semaphore_create(1);
    });
    uint64_t last = 0, judged = 0;
    __unused uint32_t mean = 0;
    Running run = { .camera = NoCamera };
    AlignLeft left = { .cells = NULL };
    align_load();
    for (int i = 0; i < Cameras; i++) if (lost[i] >= most[i]) lost[i] = most[i] - 1;
    for (;;) @autoreleasepool {
        os_unfair_lock_lock(&pump.lock);
        NSArray<CameraStream *> *streams = [pump.streams.allObjects sortedArrayUsingComparator:^NSComparisonResult(CameraStream *a, CameraStream *b) {
            return a->turn > b->turn ? NSOrderedAscending : NSOrderedDescending;
        }];
        if (!streams.count) {
            /* Without the lock: who takes the last picture may be stopping a stream. */
            os_unfair_lock_unlock(&pump.lock);
            way_wait();
            os_unfair_lock_lock(&pump.lock);
            if (pump.streams.count) {
                os_unfair_lock_unlock(&pump.lock);
                continue;
            }
            pump.thread = false;
            if (run.camera != NoCamera) shot_end(&shot, &looks[run.camera]);
            /* Under the lock: the next thread starts the camera after this one has stopped it. */
            if (run.camera != NoCamera) IOConnectCallScalarMethod(service.port, AppleCameraStop, NULL, 0, NULL, NULL);
            running_end(&run);
            os_unfair_lock_unlock(&pump.lock);
            free(left.cells);
            camera_log("camera off");
            return NULL;
        }
        os_unfair_lock_unlock(&pump.lock);
        /* The stream that was started last decides. */
        bool broken[Cameras];
        int camera = NoCamera;
        CameraStream *chosen = nil;
        for (int i = 0; i < Cameras; i++) broken[i] = lost[i] >= most[i];
        for (CameraStream *s in streams) if ((camera = camera_for(s, run.camera, broken)) != NoCamera) { chosen = s; break; }
        Frame frame = { .camera = camera, .stills = camera == NoCamera || camera == Front ? StillsUnlit : StillsWait };
        if (camera != run.camera && run.camera != NoCamera) shot_end(&shot, &looks[run.camera]);
        if (camera == NoCamera && run.camera != NoCamera) {
            IOConnectCallScalarMethod(service.port, AppleCameraStop, NULL, 0, NULL, NULL);
            running_end(&run);
            camera_log("camera off: only grey pictures wanted");
        }
        if (camera != run.camera && camera != NoCamera) {
            free(left.cells), left.cells = NULL;
            if (camera == Tele) left = align_leave(&run, &focus[Main]);
            if (run.camera != NoCamera) focus_leave(&focus[run.camera]), gone[run.camera] = mach_absolute_time();
            focus_leave(&focus[camera]);
            /* The rear cameras see the same light: the last one's exposure, as much more as this one needs, is a better start than its own of long ago. */
            if (camera != Front) {
                looks[camera].most = fminf(fmaxf(expf(tint_light[camera] + models[camera].rest.light), 1), 4);
                if (rear != NoCamera && rear != camera) {
                    const float light = (float)looks[rear].exposure * expf(tint_to(models, rear, camera, 0, 0).light);
                    looks[camera].exposure = (uint64_t)fminf(fmaxf(light, PICTURE_EXPOSURE_MIN), PICTURE_EXPOSURE_MAX * looks[camera].most);
                }
                /* So with the colours, as long as they are not of long ago: then the first picture tells. */
                if (rear != NoCamera && now_seconds() - balanced[rear] < 10) {
                    if (rear != camera) {
                        const TintShift s = tint_to(models, rear, camera, looks[rear].red, looks[rear].blue);
                        looks[camera].red = fminf(fmaxf(looks[rear].red * expf(s.red), 256), 1024), looks[camera].blue = fminf(fmaxf(looks[rear].blue * expf(s.blue), 256), 1024);
                        looks[camera].judged = 8, looks[camera].held = true;
                    }
                } else looks[camera].judged = 0;
                rear = camera;
            } else if (now_seconds() - balanced[Front] >= 10) looks[Front].judged = 0;
            before = seen, seen.time = 0;
            if (before.camera == camera || before.camera == Front || camera == Front || !before.still) before.time = 0;
        }
        if (camera != run.camera && !running_start(&run, camera, picture_exposure(&looks[camera]), focus[camera].want)) {
            lost[camera]++;
            continue;
        }
        /* There and back before the same thing: the lens is right already, and if not, it will be seen. */
        if (camera != NoCamera && gone[camera]) run.begun = focus[camera].sure && seconds_since(gone[camera]) < 10, gone[camera] = 0;
        if (camera != NoCamera) {
            PictureLook *look = &looks[camera];
            uint64_t in[2] = { last, 200 }, out[5] = { 0 };
            uint32_t count = 5;
            kern_return_t rc = IOConnectCallScalarMethod(service.port, AppleCameraNext, in, 2, out, &count);
            /* iOS gives a camera ten seconds for its first picture: another one has to come in time. */
            bool late = rc == kIOReturnTimeout && camera != Ultrawide && run.since && seconds_since(run.since) > 7;
            if (shot.step != FlashNone && (rc == kIOReturnTimeout ? now_seconds() - shot.since > 4 : rc != 0)) shot_end(&shot, look);
            if (rc == kIOReturnTimeout && !late) continue;
            if (rc || count != 5 || (out[0] + 1) * run.step > service.size) {
                camera_log("camera %d, next frame: 0x%x", camera, rc);
                IOConnectCallScalarMethod(service.port, AppleCameraStop, NULL, 0, NULL, NULL);
                running_end(&run);
                lost[camera] = late ? most[camera] : lost[camera] + 1;
                if (lost[camera] >= most[camera]) camera_log("camera %d stays off", camera);
                usleep(100000);
                continue;
            }
            if (run.since) camera_log("camera %d: first frame after %.2f s", camera, seconds_since(run.since));
            run.since = 0;
            last = out[1];
            lost[camera] = 0;
            __unused uint64_t began = mach_absolute_time();
            frame.there = true, frame.number = last;
            frame.picture = running_picture(&run, service.frames + out[0] * run.step);
            frame.exposure = out[3];
            /* Before the rest: the sooner the lens moves, the less of the next frame shows it. */
            focus_turn(&focus[camera], &run, &frame, out[4], streams, chosen);
            if (run.calm.room) calm_frame(&run.calm, &frame.picture, out[3]);
            __unused uint64_t work = mach_absolute_time() - began;
            /* How far a picture moved since the one before says whether the phone is held still. */
            if (camera == Tele && left.cells && run.calm.frames >= 2) {
                const bool still = align_still(&run.calm);
                if (still) align_compare(left, &run); else if (run.calm.frames >= 6) free(left.cells);
                if (still || run.calm.frames >= 6) left.cells = NULL;
            }
            if (camera == Main) frame.beside = align_place(chosen ? zoom_of(chosen) : 1, &focus[Main]);
            frame.time = CMClockMakeHostTimeFromSystemUnits(out[2]);
            FlashTurn turn = { .light = -1 };
            const bool wanted = camera != Front && light_wanted(streams), lit = shot.step != FlashNone;
            if (lit && !wanted) shot_end(&shot, look);      /* its stream has stopped */
            else if (lit) {
                Focus *f = &focus[camera];
                turn = flash_frame(&shot, &frame.picture, frame.exposure, look, run.level, focus_busy(f) || !run.begun, (out[4] & 0xffff) != ASTEROIDS_CAMERA_NO_LENS && !f->sure && !f->held, now_seconds());
                if (turn.search) run.begun = false, run.asked = 0;
                if (turn.expose) IOConnectCallScalarMethod(service.port, AppleCameraExpose, &turn.expose, 1, NULL, NULL);
                /* Another light is no other place: the lens stays. And the frames that were lit in part are not to be in the picture. */
                if (shot.step == FlashNow) f->quiet = 0;
                if (shot.step != FlashNone && shot.frames <= FLASH_SETTLE) run.calm.frames = 0;
                if (turn.photo) *look = shot.kept, frame.stills = StillsLit;
            } else if (wanted) turn = flash_begin(&shot, &frame.picture, frame.exposure, look, now_seconds());
            if (turn.light >= 0 && !lamp_photo((unsigned)turn.light) && turn.light) shot_end(&shot, look), frame.stills = StillsUnlit;
            if (turn.light >= 0) camera_log("photo with light: %d mA, exposure %llu%s", turn.light, frame.exposure, turn.photo ? ", this one" : "");
            const bool shone = lit || shot.step != FlashNone;
            /* The exposure stays during a search: a brighter picture is a sharper one, by the numbers. */
            if ((!judged || last >= judged + 3) && !focus_busy(&focus[camera]) && shot.step != FlashNow && !turn.photo) {
                const uint64_t before = picture_exposure(look);
                picture_judge(&frame.picture, frame.exposure, look, &mean);
                const uint64_t after = picture_exposure(look);
                if (after != before) IOConnectCallScalarMethod(service.port, AppleCameraExpose, &after, 1, NULL, NULL);
                run.level = after == frame.exposure;
                if (look->judged) balanced[camera] = now_seconds();
                judged = last;
            }
            if (!shone && camera != Front) dark = flash_dark(dark, look->exposure);
            frame.dark = dark && camera != Front;
            if (shone) before.time = seen.time = 0;
            else if (camera != Front) {
                seen.camera = camera, seen.time = now_seconds(), seen.still = run.calm.frames >= 3 && align_still(&run.calm), seen.red = look->red, seen.blue = look->blue, seen.exposure = frame.exposure;
                tint_look(&frame.picture, &seen.tint);
                if (before.time > 0 && run.calm.frames >= 2) {
                    const bool now = align_still(&run.calm), late = seen.time - before.time > 1.5;
                    if (now && !late && !look->held) tint_learned(models, &before, camera, &seen.tint, seen.exposure, look);
                    if ((now && !look->held) || late || run.calm.frames >= 12) before.time = 0;
                }
            }
            frame.look = *look, frame.look.lift = picture_lift(look, frame.exposure);
            if (turn.photo || shot.step == FlashNow) frame.look = turn.look;
#ifdef CAMERA_DEBUG
            report(&frame, last, mean, &run.calm, work);
#endif
        } else {
            usleep(33000);
            for (CameraStream *s in streams) { os_unfair_lock_lock(&s->lock); s->search = false, s->taken = s->command; os_unfair_lock_unlock(&s->lock); }
            frame.time = CMClockGetTime(CMClockGetHostTimeClock());
        }
        hand_over(streams, &frame);
    }
}

static void pump_set(CameraStream *s, bool on) {
    os_unfair_lock_lock(&pump.lock);
    if (!pump.streams) pump.streams = [NSHashTable hashTableWithOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality];
    if (on) s->turn = ++pump.turns, [pump.streams addObject:s]; else [pump.streams removeObject:s];
    if (on && !pump.thread) {
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, 1 << 20);
        /* As the parts it hands out and then waits for: it takes one of them itself, and everything waits when others push it aside. */
        pthread_attr_set_qos_class_np(&attributes, QOS_CLASS_USER_INTERACTIVE, 0);
        pump.thread = !pthread_create(&thread, &attributes, pump_thread, NULL);
        pthread_attr_destroy(&attributes);
    }
    os_unfair_lock_unlock(&pump.lock);
}

#ifdef CAMERA_DEBUG
/* Every camera for eight seconds, a minute and a half after the start, without an app: only numbers go to the log. The streams belong to nobody
 * and do not run, so no frame leaves the plug-in. */
static void test_alone(NSArray<NSDictionary *> *list) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
        int64_t from = 90;
        for (NSDictionary *about in list) for (int near = 0; near <= (about[@"Tele"] ? 1 : 0); near++, from += 10) {
            CameraStream *s = [CameraStream new];
            s->lock = OS_UNFAIR_LOCK_INIT, s->about = about, s->kinds = about[@"Formats"], s->outputs = default_outputs(), s->last = kCMTimeInvalid;
            s->values = [@{ @"ZoomFactor": near ? @2 : @1 } mutableCopy], s->stills = [NSMutableArray array], s->place = -1;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, from * (int64_t)NSEC_PER_SEC), queue, ^{
                camera_log("test without an app: %s, zoom %d", [about[@"Name"] UTF8String], near + 1);
                pump_set(s, true);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * (int64_t)NSEC_PER_SEC), queue, ^{ pump_set(s, false); });
            });
        }
    });
}
#endif

/* --- the stream's table --- */
typedef struct { void *mine; } Storage;      /* a retained CameraStream or CameraDevice */
static id mine(Object object) {
    Storage *s = object ? object_storage(object) : NULL;
    return s && s->mine ? (__bridge id)s->mine : nil;
}
static void gone(Object object) {
    Storage *s = object_storage(object);
    if (s && s->mine) CFRelease(s->mine), s->mine = NULL;
}
/* cameracaptured may hold 150 MB while no app uses the camera, and is killed above that; the pools of one camera hold up to that much. */
static void pools_later(CameraStream *s) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSMutableArray *pools = [NSMutableArray array];
        os_unfair_lock_lock(&s->lock);
        if (!s->running) {
            for (id v in dictionary(s->values[@"BufferPoolsByOutput"]).allValues) if (pool_of(v)) [pools addObject:v];
            for (id v in s->outputs.allValues) if (pool_of(dictionary(v)[@"BufferPool"])) [pools addObject:dictionary(v)[@"BufferPool"]];
        }
        os_unfair_lock_unlock(&s->lock);
        for (id v in pools) CVPixelBufferPoolFlush(pool_of(v), kCVPixelBufferPoolFlushExcessBuffers);
    });
}
static OSStatus stream_run(Object object, bool on) {
    CameraStream *s = mine(object);
    if (!s) return ErrorParameter;
    os_unfair_lock_lock(&s->lock);
    bool invalid = s->invalid, change = s->running != on;
    if (!invalid || !on) s->running = on;
    if (on) s->last = kCMTimeInvalid, s->runs += change;
    else [s->stills removeAllObjects];
    os_unfair_lock_unlock(&s->lock);
    if (invalid && on) return ErrorInvalidated;
    if (!change) return noErr;
    camera_log("%s: %s after %llu frames", [s->about[@"Name"] UTF8String], on ? "start" : "stop", s->sent);
    pump_set(s, on);
    if (!on) wait_for_given(s), pools_later(s);
    if (!invalid) notification_post(notification_center(), on ? CFSTR("StreamStarted") : CFSTR("StreamStopped"), object, NULL);
    return noErr;
}
static OSStatus stream_start(Object object) { return stream_run(object, true); }
static OSStatus stream_stop(Object object) { return stream_run(object, false); }
static void stream_invalidate(Object object) {
    CameraStream *s = mine(object);
    if (!s) return;
    os_unfair_lock_lock(&s->lock);
    s->invalid = true;
    os_unfair_lock_unlock(&s->lock);
    stream_run(object, false);
}
static void stream_finalize(Object object) { stream_invalidate(object); gone(object); }
static CFStringRef stream_describe(Object object) {
    CameraStream *s = mine(object);
    return CFStringCreateWithFormat(NULL, NULL, CFSTR("<AsteroidsCameraStream %p %@>"), object, (__bridge CFStringRef)(s ? s->about[@"Name"] : @"-"));
}
static OSStatus stream_copy(Object object, CFStringRef key, __unused CFAllocatorRef allocator, void *out) {
    CameraStream *s = mine(object);
    return s && key && out ? [s copy:(__bridge NSString *)key to:out] : ErrorParameter;
}
static OSStatus stream_set(Object object, CFStringRef key, CFTypeRef value) {
    CameraStream *s = mine(object);
    return s && key ? [s set:(__bridge NSString *)key to:(__bridge id)value] : ErrorParameter;
}
static OSStatus stream_attach(Object object, CMSampleBufferRef sample, __unused CFDictionaryRef options) {
    CameraStream *s = mine(object);
    CVPixelBufferRef buffer = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
    if (!s || !buffer || CMGetAttachment(sample, CFSTR("MetadataDictionary"), NULL)) return noErr;
    os_unfair_lock_lock(&s->lock);
    NSDictionary *kind = s.kind;
    os_unfair_lock_unlock(&s->lock);
    CMTime time = CMSampleBufferGetPresentationTimeStamp(sample);
    if (!CMTIME_IS_NUMERIC(time)) time = CMClockGetTime(CMClockGetHostTimeClock());
    CMSetAttachment(sample, CFSTR("MetadataDictionary"), (__bridge CFTypeRef)frame_metadata(s, kind, 30, time, s->sent, NULL, buffer, false), kCMAttachmentMode_ShouldPropagate);
    return noErr;
}
static OSStatus stream_prepare(__unused Object object) { return noErr; }

static const BaseClass stream_base = { 1, sizeof(Storage), NULL, stream_invalidate, stream_finalize, stream_describe, stream_copy, stream_set };
static const StreamClass stream_calls = { 3, stream_start, stream_stop, stream_attach, stream_prepare };
static const StreamTable stream_table = { 0, &stream_base, &stream_calls };

/* --- the device --- */
@interface CameraDevice : NSObject {
@public
    os_unfair_lock lock;
    bool invalid;
    NSArray *streams;
    NSMutableDictionary *values;
}
@end
@implementation CameraDevice
@end

static NSDictionary *device_properties(void) {
    static NSDictionary *all;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        all = @{ @"SupportedPropertiesDictionary": described(@"Collection", @"ReadOnly"), @"StreamArray": described(@"Collection", @"ReadOnly"),
                 @"Clock": described(@"Clock", @"ReadOnly"), @"FirmwareLoaded": described(@"Boolean", @"ReadOnly"), @"Hidden": described(@"Boolean", @"ReadOnly"),
                 @"UniqueID": described(@"String", @"ReadOnly"), @"LocalizedName": described(@"String", @"ReadOnly"), @"NonLocalizedName": described(@"String", @"ReadOnly"),
                 @"SupportedISPProcessionSessionTypes": described(@"Collection", @"ReadOnly"), @"MemoryPoolID": described(@"Number", @"ReadWrite"),
                 @"ClientPriority": described(@"Number", @"ReadWrite") };
    });
    return all;
}
static void device_invalidate(Object object) {
    CameraDevice *d = mine(object);
    if (!d) return;
    os_unfair_lock_lock(&d->lock);
    d->invalid = true;
    os_unfair_lock_unlock(&d->lock);
}
static void device_finalize(Object object) { device_invalidate(object); gone(object); }
static CFStringRef device_describe(Object object) { return CFStringCreateWithFormat(NULL, NULL, CFSTR("<AsteroidsCameraDevice %p>"), object); }
static OSStatus device_copy(Object object, CFStringRef name, __unused CFAllocatorRef allocator, void *out) {
    CameraDevice *d = mine(object);
    if (!d || !name || !out) return ErrorParameter;
    NSString *key = (__bridge NSString *)name;
    os_unfair_lock_lock(&d->lock);
    OSStatus rc = d->invalid ? ErrorInvalidated : noErr;
    id value = d->values[key];
    if (!value) value = @{ @"SupportedPropertiesDictionary": device_properties(), @"StreamArray": d->streams, @"Clock": (__bridge id)CMClockGetHostTimeClock(), @"FirmwareLoaded": @YES,
                           @"Hidden": @NO, @"UniqueID": @"AsteroidsCamera", @"LocalizedName": @"Camera", @"NonLocalizedName": @"Camera", @"SupportedISPProcessionSessionTypes": @[],
                           @"MemoryPoolID": @0, @"ClientPriority": @0 }[key];
    os_unfair_lock_unlock(&d->lock);
    if (!rc && !value) rc = ErrorNotSupported, unexpected("device, read", key);
    if (!rc) *(CFTypeRef *)out = CFBridgingRetain(value);
    return rc;
}
static OSStatus device_set(Object object, CFStringRef name, CFTypeRef value) {
    CameraDevice *d = mine(object);
    if (!d || !name) return ErrorParameter;
    NSString *key = (__bridge NSString *)name;
    os_unfair_lock_lock(&d->lock);
    OSStatus rc = d->invalid ? ErrorInvalidated : noErr;
    if (!rc) d->values[key] = (__bridge id)value;
    os_unfair_lock_unlock(&d->lock);
    if (!device_properties()[key]) unexpected("device, set", key);
    return rc;
}
static OSStatus device_control(__unused Object object, __unused CFArrayRef streams, __unused CFDictionaryRef options) { return noErr; }

static const BaseClass device_base = { 1, sizeof(Storage), NULL, device_invalidate, device_finalize, device_describe, device_copy, device_set };
static const DeviceClass device_calls = { 1, NULL, device_control, device_control };
static const DeviceTable device_table = { 0, &device_base, &device_calls };

static id make(CFAllocatorRef allocator, const void *table, CFTypeID type, id content) {
    Object object = NULL;
    if (object_create(allocator, table, type, &object) || !object) return nil;
    ((Storage *)object_storage(object))->mine = (void *)CFBridgingRetain(content);
    return CFBridgingRelease(object);
}

__attribute__((visibility("default")))
OSStatus ISPCaptureDeviceCreate(CFAllocatorRef allocator, __unused CFDictionaryRef options, CFTypeRef *out) {
    if (!out) return ErrorParameter;
    *out = NULL;
    if (!resolve()) return ErrorNotSupported;
    @autoreleasepool {
        camera_install_hooks();
        NSDictionary *settings = [NSDictionary dictionaryWithContentsOfFile:@CAMERA_STREAMS];
        NSArray *cameras = settings[@"Streams"];
        static dispatch_once_t once;
        dispatch_once(&once, ^{ tint_white(dictionary(settings[@"White"])); });
        NSMutableArray *streams = [NSMutableArray array];
        for (NSDictionary *about in cameras) {
            CameraStream *s = [CameraStream new];
            s->lock = OS_UNFAIR_LOCK_INIT;
            s->about = about, s->kinds = about[@"Formats"], s->outputs = default_outputs(), s->last = kCMTimeInvalid;
            s->values = [NSMutableDictionary dictionary], s->stills = [NSMutableArray array], s->place = -1;
            NSMutableArray *formats = [NSMutableArray array];
            for (NSDictionary *kind in s->kinds) [formats addObject:format_entry(kind, about) ?: @{}];
            s->formats = formats;
            id stream = make(allocator, &stream_table, stream_class(), s);
            if (stream) [streams addObject:stream];
        }
        CameraDevice *d = [CameraDevice new];
        d->lock = OS_UNFAIR_LOCK_INIT;
        d->streams = streams, d->values = [NSMutableDictionary dictionary];
        id device = streams.count ? make(allocator, &device_table, device_class(), d) : nil;
        camera_log("device: %lu of %lu cameras", (unsigned long)streams.count, (unsigned long)cameras.count);
        if (!device) return ErrorParameter;
        *out = CFBridgingRetain(device);
#ifdef CAMERA_DEBUG
        test_alone(cameras);
#endif
    }
    return noErr;
}
