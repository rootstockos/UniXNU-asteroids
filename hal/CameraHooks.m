/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Changes to CMCapture inside cameracaptured, which this phone's plug-in needs because Apple's image processor, scaler and neural engine
 * are not there. What to change was found by camera/FuxiIspCapture.m of https://github.com/Mrioosts/UniXNU-fuxi, for the same build.
 * A class or method that is missing is left out; the log says how many were found. */
#import <CoreMedia/CoreMedia.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <os/log.h>
#include "CameraPlugIn.h"
#include "CameraTurn.h"

static unsigned hooked, missing;
/* The method of this class itself: a hook on an inherited one would change every other class below the parent. */
static IMP replace(const char *class, bool of_class, const char *name, id block) {
    Class c = objc_getClass(class);
    if (c && of_class) c = object_getClass(c);
    SEL selector = sel_registerName(name);
    Method method = c ? class_getInstanceMethod(c, selector) : NULL;
    if (!method) {
        missing++;
        camera_log("hook: no %s %s", class, name);
        return NULL;
    }
    IMP old = method_getImplementation(method);
    IMP now = imp_implementationWithBlock(block);
    if (!class_addMethod(c, selector, now, method_getTypeEncoding(method))) method_setImplementation(method, now);
    hooked++;
    return old;
}
static id ask(id object, const char *name) { return object ? ((id (*)(id, SEL))objc_msgSend)(object, sel_registerName(name)) : nil; }

/* Numbers the app asks for that need the processor: never more than `most`. */
static void limit(const char *class, const char *getter, const char *setter, long most) {
    Method method = class_getInstanceMethod(objc_getClass(class), sel_registerName(getter));
    char type = method ? method_getTypeEncoding(method)[0] : 0;
    SEL get = sel_registerName(getter), set = sel_registerName(setter);
    __block IMP old;
    if (type == 'i' || type == 'I') {
        old = replace(class, false, getter, ^int(id me) { int v = ((int (*)(id, SEL))old)(me, get); return v > most ? (int)most : v; });
        __block IMP before = NULL;
        before = replace(class, false, setter, ^(id me, int v) { ((void (*)(id, SEL, int))before)(me, set, v > most ? (int)most : v); });
    } else if (type == 'q' || type == 'Q') {
        old = replace(class, false, getter, ^long(id me) { long v = ((long (*)(id, SEL))old)(me, get); return v > most ? most : v; });
        __block IMP before = NULL;
        before = replace(class, false, setter, ^(id me, long v) { ((void (*)(id, SEL, long))before)(me, set, v > most ? most : v); });
    } else camera_log("hook: %s %s has the type %c", class, getter, type ? type : '-');
}

/* The nodes for noise reduction, HDR and the still image processor pass the picture on as it is. Their own preparation loads what is
 * not there, their parent's is still needed. */
static void pass_through(const char *class, bool emits) {
    Class c = objc_getClass(class);
    SEL prepare = sel_registerName("prepareForCurrentConfigurationToBecomeLive");
    IMP parent = c ? class_getMethodImplementation(class_getSuperclass(c), prepare) : NULL;
    if (parent) replace(class, false, "prepareForCurrentConfigurationToBecomeLive", ^(id me) { ((void (*)(id, SEL))parent)(me, prepare); });
    replace(class, false, "renderSampleBuffer:forInput:", ^(id me, CMSampleBufferRef sample, __unused id input) {
        id output = emits ? ask(me, "output") : nil;
        if (output) ((void (*)(id, SEL, CMSampleBufferRef))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample);
    });
}

/* Without the Apple encoder, photos are written by the software encoder of VideoProcessing. */
static void software_encoder(void) {
    void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
    void *toolbox = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW);
    void *create = codec ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
    int (*add)(uint32_t, CFDictionaryRef, void *) = toolbox ? (int (*)(uint32_t, CFDictionaryRef, void *))dlsym(toolbox, "VTRegisterVideoEncoderWithInfo") : NULL;
    CFStringRef *identifier = toolbox ? dlsym(toolbox, "kVTVideoEncoderList_EncoderID") : NULL, *name = toolbox ? dlsym(toolbox, "kVTVideoEncoderList_EncoderName") : NULL;
    CFStringRef *hardware = toolbox ? dlsym(toolbox, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
    int rc = -1;
    if (create && add && identifier && name && hardware)
        rc = add('hvc1', (__bridge CFDictionaryRef)@{ (__bridge id)*identifier: @"com.apple.videotoolbox.videoencoder.hevc.vcp", (__bridge id)*name: @"HEVC (software)",
                                                     (__bridge id)*hardware: @NO }, create);
    camera_log("software encoder: %d", rc);
}

/* How long iOS takes for a photo, step by step from its picture, and when the file is finished: the preview gives way until then. */
static void photo_steps(void) {
    static const char class[] = "BWCMPhotoEncoderManager";
    SEL render = sel_registerName("renderSampleBuffer:forInput:"), open = sel_registerName("openContainerWithOptions:settingsID:");
    SEL add = sel_registerName("addMainImage:metadata:options:imageHandleOut:"), finish = sel_registerName("closeContainerAndCopySurfaceOut:");
    __block IMP rendered = NULL, opened = NULL, added = NULL, finished = NULL;
    rendered = replace("BWPhotoEncoderNode", false, sel_getName(render), ^(id me, CMSampleBufferRef sample, id input) {
        const double from = camera_photo_age();
        ((void (*)(id, SEL, CMSampleBufferRef, id))rendered)(me, render, sample, input);
        camera_log("photo: at the encoder after %.2f s, left it after %.2f s", from, camera_photo_age());
    });
    opened = replace(class, false, sel_getName(open), ^int(id me, id options, int64_t settings) {
        const int rc = ((int (*)(id, SEL, id, int64_t))opened)(me, open, options, settings);
        camera_log("photo: file opened after %.2f s: %d", camera_photo_age(), rc);
        return rc;
    });
    added = replace(class, false, sel_getName(add), ^int(id me, void *image, id metadata, id options, int64_t *handle) {
        const double from = camera_photo_age();
        const int rc = ((int (*)(id, SEL, void *, id, id, int64_t *))added)(me, add, image, metadata, options, handle);
        camera_log("photo: picture given to the encoder from %.2f to %.2f s: %d", from, camera_photo_age(), rc);
        return rc;
    });
    finished = replace(class, false, sel_getName(finish), ^int(id me, void **surface) {
        const double from = camera_photo_age();
        const int rc = ((int (*)(id, SEL, void **))finished)(me, finish, surface);
        camera_photo_done();
        camera_log("photo: file closed from %.2f to %.2f s: %d, %llu KB", from, camera_photo_age(), rc,
                   ((unsigned long long (*)(id, SEL))objc_msgSend)(me, sel_registerName("containerSize")) / 1024);
        return rc;
    });
}

#ifdef CAMERA_DEBUG
/* cameracaptured's own errors, in the kernel's log: copying the phone's log files takes ten minutes, and its sandbox keeps the process from
 * reading its own log (com.apple.OSLogService). libsystem_trace calls this for every message of the process. */
typedef void (^Listener)(os_log_type_t, void *);
static Listener listener_before;
static char *(*message_text)(void *);
static void heard(os_log_type_t type, void *message) {
    static _Thread_local bool inside;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static uint64_t seen[400];
    static unsigned count;
    if (listener_before) listener_before(type, message);
    if (inside || type < OS_LOG_TYPE_ERROR) return;
    inside = true;
    char *text = message_text(message);
    if (text && strncmp(text, "[camera]", 8)) {
        /* Each kind of message once: without its numbers. */
        uint64_t kind = 14695981039346656037ull;
        for (const char *c = text; *c; c++) if (*c < '0' || *c > '9') kind = (kind ^ (uint8_t)*c) * 1099511628211ull;
        bool known = false;
        os_unfair_lock_lock(&lock);
        for (unsigned i = 0; i < count && !known; i++) known = seen[i] == kind;
        if (!known && count < 400) seen[count++] = kind; else known = true;
        os_unfair_lock_unlock(&lock);
        if (!known) camera_log("os: %.400s", text);
    }
    free(text);
    inside = false;
}
static void follow_errors(void) {
    Listener (*set)(os_log_type_t, Listener) = (Listener (*)(os_log_type_t, Listener))dlsym(RTLD_DEFAULT, "os_log_set_hook");
    message_text = (char *(*)(void *))dlsym(RTLD_DEFAULT, "os_log_copy_message_string");
    camera_log("own log: %s", set && message_text ? "followed" : "not available");
    if (set && message_text) listener_before = set(OS_LOG_TYPE_ERROR, ^(os_log_type_t type, void *message) { heard(type, message); });
}
static id member(id object, const char *name) {
    Ivar v = object ? class_getInstanceVariable(object_getClass(object), name) : NULL;
    return v ? object_getIvar(object, v) : nil;
}
static void waits(id graph, unsigned n, int64_t after) {
    static const char *const groups[] = { "_startGroup", "_sourceNodesStartGroup", "_nonDeferredSourceNodesStartGroup" };
    bool waiting = false;
    for (unsigned i = 0; i < 3; i++) {
        dispatch_group_t group = member(graph, groups[i]);
        if (!group || !dispatch_group_wait(group, DISPATCH_TIME_NOW)) continue;
        waiting = true;
        camera_log("start %u: after %lld s %s is not done", n, after, groups[i]);
    }
    if (!waiting) return;
    int64_t (*number)(id, SEL) = (int64_t (*)(id, SEL))objc_msgSend;
    for (id sink in [member(graph, "_sinkNodes") copy]) if (!((BOOL (*)(id, SEL))objc_msgSend)(sink, sel_registerName("isActive")))
        camera_log("start %u: receiver %s %s is %s", n, object_getClassName(sink), [ask(sink, "sinkID") description].UTF8String ?: "-", [ask(sink, "currentStateDebugString") description].UTF8String ?: "-");
    int64_t most = 0;
    NSArray *nodes = [member(graph, "_nodes") copy];
    for (id node in nodes) most = MAX(most, number(node, sel_registerName("preparedConfigurationID")));
    for (id node in nodes) if (number(node, sel_registerName("preparedConfigurationID")) < most)
        camera_log("start %u: %s %s is not prepared", n, object_getClassName(node), [ask(node, "name") description].UTF8String ?: "-");
}
static void diagnose(void) {
    SEL resolve = sel_registerName("resolveCommonBufferFormat");
    __block IMP resolved = NULL;
    resolved = replace("BWNodeConnection", false, "resolveCommonBufferFormat", ^BOOL(id me) {
        BOOL ok = ((BOOL (*)(id, SEL))resolved)(me, resolve);
        static unsigned n;
        if (!ok && n++ < 12) {
            id output = ask(me, "output"), input = ask(me, "input");
            camera_log("no common format: %s -> %s, %s | %s", object_getClassName(ask(output, "node")), object_getClassName(ask(input, "node")),
                       [ask(output, "formatRequirements") description].UTF8String ?: "-", [ask(input, "formatRequirements") description].UTF8String ?: "-");
        }
        return ok;
    });
    SEL commit = sel_registerName("commitConfigurationWithID:error:");
    __block IMP committed = NULL;
    committed = replace("BWGraph", false, "commitConfigurationWithID:error:", ^BOOL(id me, int64_t number, NSError *__autoreleasing *error) {
        @try {
            BOOL ok = ((BOOL (*)(id, SEL, int64_t, NSError *__autoreleasing *))committed)(me, commit, number, error);
            static unsigned n;
            if (!ok || n++ < 4) camera_log("graph %lld: %s", number, ok ? "ok" : error && *error ? (*error).description.UTF8String : "failed");
            return ok;
        } @catch (NSException *e) {
            camera_log("graph %lld: %s: %s", number, e.name.UTF8String, e.reason.UTF8String);
            @throw;
        }
    });
    /* A start that takes long: who is not ready? After ten seconds iOS gives up without a name, and ends the process. */
    SEL begin = sel_registerName("start:");
    __block IMP begun = NULL;
    begun = replace("BWGraph", false, "start:", ^BOOL(id me, NSError *__autoreleasing *error) {
        static _Atomic unsigned starts;
        unsigned n = ++starts;
        __weak id graph = me;
        for (int64_t after = 4; after <= 8; after += 4) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, after * (int64_t)NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @try { waits(graph, n, after); } @catch (NSException *e) { camera_log("start %u: %s", n, e.reason.UTF8String); }
        });
        BOOL ok = ((BOOL (*)(id, SEL, NSError *__autoreleasing *))begun)(me, begin, error);
        if (!ok) camera_log("start %u: %s", n, error && *error ? (*error).description.UTF8String : "failed");
        return ok;
    });
    SEL make = sel_registerName("newPixelBuffer");
    __block IMP made = NULL;
    made = replace("BWPixelBufferPool", false, "newPixelBuffer", ^void *(id me) {
        void *buffer = ((void *(*)(id, SEL))made)(me, make);
        static unsigned n;
        if (!buffer && n++ < 16) {
            uint32_t f = ((uint32_t (*)(id, SEL))objc_msgSend)(me, sel_registerName("pixelFormat"));
            camera_log("no buffer of %c%c%c%c 0x%x: %s", f >> 24, f >> 16 & 255, f >> 8 & 255, f & 255, f, [ask(me, "videoFormat") description].UTF8String ?: "-");
        }
        return buffer;
    });
}
#endif

/* The preview is cut out of the picture, made smaller, turned and mirrored by a scaler that is not there. VideoToolbox then does it, for the front camera in
 * 150 ms a picture; this in a few. What it does not know goes to VideoToolbox as before. */
typedef struct {
    OSStatus (*get)(void *, CFStringRef, CFAllocatorRef, void *);
    CFStringRef rotation, right, left, half, mirror, upside, histogram;
} Turning;
static const Turning *turning(void) {
    static Turning t;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *box = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW);
        const struct { const char *name; CFStringRef *to; } names[] = {
            { "kVTPixelRotationPropertyKey_Rotation", &t.rotation }, { "kVTRotation_CW90", &t.right }, { "kVTRotation_CCW90", &t.left }, { "kVTRotation_180", &t.half },
            { "kVTPixelRotationPropertyKey_FlipHorizontalOrientation", &t.mirror }, { "kVTPixelRotationPropertyKey_FlipVerticalOrientation", &t.upside },
            { "kVTPixelRotationPropertyKey_EnableHistogram", &t.histogram } };
        bool all = box != NULL;
        for (size_t i = 0; all && i < sizeof names / sizeof *names; i++) {
            CFStringRef *v = dlsym(box, names[i].name);
            if (v && *v) *names[i].to = *v; else all = false;
        }
        t.get = all ? dlsym(box, "VTSessionCopyProperty") : NULL;
    });
    return &t;
}
static id turn_property(void *session, CFStringRef name) {
    CFTypeRef v = NULL;
    return turning()->get(session, name, NULL, &v) || !v ? nil : CFBridgingRelease(v);
}
static TurnPlane turn_plane(CVPixelBufferRef b, size_t i, CGRect r) {
    const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(b, i), bytes = i + 1;
    return (TurnPlane){ (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, i) + (size_t)r.origin.y / bytes * stride + (size_t)r.origin.x, stride, (int)r.size.width / (int)bytes, (int)r.size.height / (int)bytes, (int)bytes };
}
/* What it was not for, or NULL when it is done. */
static const char *turn_quickly(void *session, CVPixelBufferRef from, CGRect part, CVPixelBufferRef to, CGRect place, bool black) {
    const Turning *t = turning();
    if (!t->get || !session || !from || !to) return "no session";
    const OSType format = CVPixelBufferGetPixelFormatType(from);
    if ((format != '420f' && format != '420v') || CVPixelBufferGetPixelFormatType(to) != format || CVPixelBufferGetPlaneCount(from) != 2 || CVPixelBufferGetPlaneCount(to) != 2) return "the format";
    const CGRect whole = CGRectMake(0, 0, CVPixelBufferGetWidth(from), CVPixelBufferGetHeight(from)), all = CGRectMake(0, 0, CVPixelBufferGetWidth(to), CVPixelBufferGetHeight(to));
    if (!CGRectContainsRect(CGRectInset(whole, -1, -1), part) || !CGRectContainsRect(CGRectInset(all, -1, -1), place)) return "the place";
    part = CGRectIntersection(part, whole), place = CGRectIntersection(place, all);
    const double left = 2 * round(CGRectGetMinX(place) / 2), top = 2 * round(CGRectGetMinY(place) / 2);
    place = CGRectMake(left, top, 2 * round(CGRectGetMaxX(place) / 2) - left, 2 * round(CGRectGetMaxY(place) / 2) - top);
    if (place.size.width < 16 || place.size.height < 16 || CGRectGetMaxX(place) > all.size.width || CGRectGetMaxY(place) > all.size.height) return "the size";
    if ([turn_property(session, t->histogram) boolValue]) return "the histogram";
    NSString *rotation = turn_property(session, t->rotation);
    const bool upside = [turn_property(session, t->upside) boolValue], mirror = [turn_property(session, t->mirror) boolValue] != upside;
    const int quarters = (([rotation isEqual:(__bridge id)t->right] ? 1 : [rotation isEqual:(__bridge id)t->half] ? 2 : [rotation isEqual:(__bridge id)t->left] ? 3 : 0) + (upside ? 2 : 0)) & 3;
    /* Other colours are VideoToolbox's to make. */
    const CFStringRef colours[] = { kCVImageBufferYCbCrMatrixKey, kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey };
    for (int i = 0; i < 3; i++) {
        const id a = CFBridgingRelease(CVBufferCopyAttachment(from, colours[i], NULL)), b = CFBridgingRelease(CVBufferCopyAttachment(to, colours[i], NULL));
        if (a && b && ![a isEqual:b]) return "the colours";
    }
    if (CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly)) return "the source's memory";
    if (CVPixelBufferLockBaseAddress(to, 0)) { CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly); return "the memory"; }
    Turn turns[2] = { 0 };
    const char *wrong = NULL;
    for (size_t i = 0; i < 2 && !wrong; i++) {
        const double s = i ? .5 : 1;
        if (!turn_prepare(&turns[i], turn_plane(from, i, whole), (TurnRect){ part.origin.x * s, part.origin.y * s, part.size.width * s, part.size.height * s }, turn_plane(to, i, place), quarters, mirror)) wrong = "the scale";
    }
    if (!wrong) {
        if (black && !CGRectEqualToRect(place, all)) for (size_t i = 0; i < 2; i++) {
            const TurnPlane p = turn_plane(to, i, all), q = turn_plane(to, i, place);
            const int fill = i ? 128 : format == '420v' ? 16 : 0;
            const size_t x = (size_t)place.origin.x, wide = (size_t)place.size.width, row = (size_t)(p.width * p.bytes);
            const int y = (int)place.origin.y / (int)(i + 1);
            for (int j = 0; j < p.height; j++) {
                uint8_t *line = p.data + (size_t)j * p.stride;
                if (j < y || j >= y + q.height) memset(line, fill, row);
                else memset(line, fill, x), memset(line + x + wide, fill, row - x - wide);
            }
        }
        enum { Parts = 4 };
        const Turn *both = turns;
        __block _Atomic bool failed = false;
        dispatch_apply(2 * Parts, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t n) {
            const Turn *one = &both[n / Parts];
            const int each = ((one->high + Parts - 1) / Parts + 7) & ~7, first = (int)(n % Parts) * each, end = MIN(first + each, one->high);
            if (first < end && !turn_part(one, first, end)) failed = true;
        });
        if (failed) wrong = "memory";
    }
    turn_done(&turns[0]), turn_done(&turns[1]);
    CVPixelBufferUnlockBaseAddress(to, 0), CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
    if (wrong) return wrong;
    NSMutableDictionary *about = [CFBridgingRelease(CVBufferCopyAttachments(from, kCVAttachmentMode_ShouldPropagate)) mutableCopy];
    [about removeObjectsForKeys:@[ (__bridge id)kCVImageBufferCleanApertureKey, (__bridge id)kCVImageBufferPixelAspectRatioKey, (__bridge id)kCVImageBufferDisplayDimensionsKey ]];
    if (about.count) CVBufferSetAttachments(to, (__bridge CFDictionaryRef)about, kCVAttachmentMode_ShouldPropagate);
    return NULL;
}
static NSString *turn_kind(CVPixelBufferRef b) {
    const uint32_t f = CFSwapInt32HostToBig(CVPixelBufferGetPixelFormatType(b));
    return [NSString stringWithFormat:@"%zux%zu %.4s", CVPixelBufferGetWidth(b), CVPixelBufferGetHeight(b), (const char *)&f];
}
static void quick_turns(void) {
    SEL selector = sel_registerName("doPixelRotationTransferWithSession:sourceBuffer:sourceRect:destinationBuffer:destinationRect:blackFillUnalignedEdges:");
    __block IMP before = NULL;
    before = replace("BWPixelBufferTransferRenderer", false, sel_getName(selector), ^int(id me, void *session, CVPixelBufferRef from, CGRect part, CVPixelBufferRef to, CGRect place, BOOL black) {
        const char *wrong = turn_quickly(session, from, part, to, place, black);
        const int rc = wrong ? ((int (*)(id, SEL, void *, CVPixelBufferRef, CGRect, CVPixelBufferRef, CGRect, BOOL))before)(me, selector, session, from, part, to, place, black) : 0;
        static _Atomic unsigned others;
        if (wrong && others++ % 300 == 0) camera_log("turn: %s (%.1f %.1f %.1f %.1f) to %s (%.1f %.1f %.1f %.1f) by VideoToolbox because of %s: %d", turn_kind(from).UTF8String, part.origin.x, part.origin.y,
                                                     part.size.width, part.size.height, turn_kind(to).UTF8String, place.origin.x, place.origin.y, place.size.width, place.size.height, wrong, rc);
        return rc;
    });
}

static void uncaught(NSException *e) {
    NSArray *stack = e.callStackSymbols;
    camera_log("exception %s: %s | %s", e.name.UTF8String, e.reason.UTF8String, [[stack subarrayWithRange:NSMakeRange(0, MIN(stack.count, 8ul))] componentsJoinedByString:@" | "].UTF8String);
}

void camera_install_hooks(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSSetUncaughtExceptionHandler(uncaught);
        dlopen("/System/Library/PrivateFrameworks/CMImaging.framework/CMImaging", RTLD_LAZY);
        /* The scaler that is not there says it can scale by 0, and every preview frame is dropped before VideoToolbox could scale it.
         * Both are how many times: the smallest scale is 1 / maxDownscale. With 1/16 here a video went through a picture of 120x66 pixels, since nothing
         * but making larger seemed possible. */
        replace("FigM2MController", true, "maxUpscale", ^CGSize(__unused id me) { return CGSizeMake(16, 16); });
        replace("FigM2MController", true, "maxDownscale", ^CGSize(__unused id me) { return CGSizeMake(16, 16); });
        for (NSString *name in @[ @"minSourceWidth", @"minSourceHeight", @"minDestinationWidth", @"minDestinationHeight" ])
            replace("FigM2MController", true, name.UTF8String, ^int(__unused id me) { return 16; });
        replace("FigCaptureSourceVideoFormat", false, "configureForSoftISPSupport", ^BOOL(__unused id me) { return NO; });
        pass_through("BWGNRNode", true);
        pass_through("BWHDRNode", true);
        pass_through("BWSISNode", true);
        pass_through("BWSmartFramingPerceptionSinkNode", false);
        replace("BWMattingV2InferenceConfiguration", false, "enabledMattes", ^unsigned(__unused id me) { return 0; });
        /* An inference without a place for its result (no neural engine) reads through a null pointer. */
        SEL perform = sel_registerName("performInferencesForConnection:usingInputSampleBuffer:attachingResultsToSampleBuffer:skippingInferencesWithTypes:");
        Class scheduler = objc_getClass("BWInferenceScheduler");
        Ivar lock = class_getInstanceVariable(scheduler, "_connectionsLock"), map = class_getInstanceVariable(scheduler, "_connectionsByIdentifier");
        __block IMP performed = NULL;
        if (lock && map) performed = replace("BWInferenceScheduler", false, sel_getName(perform), ^int(id me, uint64_t connection, CMSampleBufferRef in, CMSampleBufferRef out, id skip) {
            os_unfair_lock_t l = (os_unfair_lock_t)(void *)((char *)(__bridge void *)me + ivar_getOffset(lock));
            os_unfair_lock_lock(l);
            id all = object_getIvar(me, map), one = all ? ((id (*)(id, SEL, uintptr_t))objc_msgSend)(all, sel_registerName("objectForKey:"), (uintptr_t)connection) : nil;
            id place = ask(one, "framebuffer");
            os_unfair_lock_unlock(l);
            return place ? ((int (*)(id, SEL, uint64_t, CMSampleBufferRef, CMSampleBufferRef, id))performed)(me, perform, connection, in, out, skip) : 0;
        });
        /* A single frame for a photo: fusing several needs the processor. */
        SEL scheme = sel_registerName("stillImageNoiseReductionAndFusionScheme");
        __block IMP chosen = NULL;
        chosen = replace("FigCaptureSourceAttributes", false, sel_getName(scheme), ^int(id me) { return MIN(((int (*)(id, SEL))chosen)(me, scheme), 1); });
        limit("FigCaptureStillImageSettings", "qualityPrioritization", "setQualityPrioritization:", 1);
        limit("FigAudioCaptureConnectionConfiguration", "audioCaptureMode", "setAudioCaptureMode:", 1);
        /* This phone has no driver for its microphones. iOS starts one for every video, and when that fails it stops the camera too: the
         * session comes without its sound, like that of an app that records none. The movie is silent. */
        SEL decode = sel_registerName("initWithXPCEncoding:");
        __block IMP decoded = NULL;
        decoded = replace("FigCaptureSessionConfiguration", false, sel_getName(decode), ^void *(void *me, void *message) {
            void *session = ((void *(*)(void *, SEL, void *))decoded)(me, decode, message);
            id configuration = (__bridge id)session;
            NSArray *all = [ask(configuration, "connectionConfigurations") copy];
            Class sound = objc_getClass("FigAudioCaptureConnectionConfiguration");
            for (id one in all) if (sound && [one isKindOfClass:sound]) {
                ((void (*)(id, SEL, id))objc_msgSend)(configuration, sel_registerName("removeConnectionConfiguration:"), one);
                static dispatch_once_t said;
                dispatch_once(&said, ^{ camera_log("a session without its sound: no microphone"); });
            }
            return session;
        });
        quick_turns();
        software_encoder();
        photo_steps();
#ifdef CAMERA_DEBUG
        diagnose();
        follow_errors();
#endif
        camera_log("hooks: %u, missing %u", hooked, missing);
    });
}
