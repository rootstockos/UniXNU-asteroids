/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraTurn.h and its use in CameraHooks.m on the Mac: against the VideoToolbox it stands in for, and at the edges. */
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include "../../hal/CameraHooks.m"
#include <time.h>
void camera_log(const char *format, ...) { va_list v; va_start(v, format); vprintf(format, v); puts(""); va_end(v); }
double camera_photo_age(void) { return 1; }
void camera_photo_done(void) { }
extern OSStatus VTPixelRotationSessionRotateSubImage(VTPixelRotationSessionRef, CVPixelBufferRef, CGRect, CVPixelBufferRef, CGRect);
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static CVPixelBufferRef make(int w, int h) {
    CVPixelBufferRef b = NULL;
    CVPixelBufferCreate(NULL, w, h, '420f', (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &b);
    CVBufferSetAttachment(b, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, 1);
    CVBufferSetAttachment(b, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, 1);
    CVBufferSetAttachment(b, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, 1);
    return b;
}
static TurnPlane plane(CVPixelBufferRef b, int p) {
    return (TurnPlane){ CVPixelBufferGetBaseAddressOfPlane(b, p), CVPixelBufferGetBytesPerRowOfPlane(b, p), (int)CVPixelBufferGetWidthOfPlane(b, p), (int)CVPixelBufferGetHeightOfPlane(b, p), p + 1 };
}
static double apart(CVPixelBufferRef a, CVPixelBufferRef b, int p, int *most) {
    CVPixelBufferLockBaseAddress(a, 1), CVPixelBufferLockBaseAddress(b, 1);
    TurnPlane x = plane(a, p), y = plane(b, p); double sum = 0; *most = 0;
    for (int j = 0; j < x.height; j++) for (int i = 0; i < x.width * x.bytes; i++) { int d = abs(x.data[j * x.stride + i] - y.data[j * y.stride + i]); sum += d; if (d > *most) *most = d; }
    CVPixelBufferUnlockBaseAddress(a, 1), CVPixelBufferUnlockBaseAddress(b, 1);
    return sum / ((double)x.width * x.bytes * x.height);
}
int main(void) { @autoreleasepool {
    CVPixelBufferRef from = make(4032, 3024), wide = make(1728, 1296), tall = make(1296, 1728), wide2 = make(1728, 1296), tall2 = make(1296, 1728);
    CVPixelBufferLockBaseAddress(from, 0);
    for (int p = 0; p < 2; p++) { TurnPlane f = plane(from, p); for (int y = 0; y < f.height; y++) for (int x = 0; x < f.width; x++) for (int c = 0; c < f.bytes; c++) {
        const double k = p ? 2 : 1, u = x * k, v = y * k;
        f.data[y * f.stride + x * f.bytes + c] = (uint8_t)(128 + 50 * sin(u / 90 + v / 300 + c) + 40 * cos(v / 70 - u / 400 + 2 * c) + 20 * (u / 4032) - 15 * (v / 3024)); } }
    CVPixelBufferUnlockBaseAddress(from, 0);
    CFStringRef names[4] = { kVTRotation_0, kVTRotation_CW90, kVTRotation_180, kVTRotation_CCW90 };
    int bad = 0, good = 0;
    for (int cut = 0; cut < 2; cut++) for (int inside = 0; inside < 2; inside++) for (int q = 0; q < 4; q++) for (int m = 0; m < 4; m++) {
        CVPixelBufferRef a = q & 1 ? tall : wide, b = q & 1 ? tall2 : wide2;
        const CGRect part = cut ? CGRectMake(472, 354, 3088, 2316) : CGRectMake(0, 0, 4032, 3024), all = CGRectMake(0, 0, CVPixelBufferGetWidth(a), CVPixelBufferGetHeight(a));
        const CGRect place = inside ? CGRectInset(all, 32, 16) : all;
        VTPixelRotationSessionRef s;
        VTPixelRotationSessionCreate(NULL, &s);
        VTSessionSetProperty(s, kVTPixelRotationPropertyKey_Rotation, names[q]);
        VTSessionSetProperty(s, kVTPixelRotationPropertyKey_FlipHorizontalOrientation, m & 1 ? kCFBooleanTrue : kCFBooleanFalse);
        VTSessionSetProperty(s, kVTPixelRotationPropertyKey_FlipVerticalOrientation, m & 2 ? kCFBooleanTrue : kCFBooleanFalse);
        CVBufferSetAttachment(from, CFSTR("Mine"), (__bridge CFTypeRef)@(q + 4 * m), kCVAttachmentMode_ShouldPropagate);
        for (int k = 0; k < 2; k++) { CVPixelBufferRef o = k ? b : a; CVPixelBufferLockBaseAddress(o, 0); for (int p = 0; p < 2; p++) { TurnPlane t = plane(o, p); for (int y = 0; y < t.height; y++) memset(t.data + y * t.stride, p ? 128 : 0, (size_t)(t.width * t.bytes)); } CVPixelBufferUnlockBaseAddress(o, 0); }
        const double t0 = now();
        const OSStatus rc = VTPixelRotationSessionRotateSubImage(s, from, part, a, place);
        const double t1 = now();
        const char *wrong = turn_quickly(s, from, part, b, place, true);
        const double t2 = now();
        int m0, m1;
        const double d0 = apart(a, b, 0, &m0), d1 = apart(a, b, 1, &m1);
        const id mine = CFBridgingRelease(CVBufferCopyAttachment(b, CFSTR("Mine"), NULL));
        const bool fine = !rc && !wrong && d0 < 1 && d1 < 1 && m0 < 8 && m1 < 8 && [mine isEqual:@(q + 4 * m)];
        if (fine) good++; else bad++, printf("cut %d inside %d turned %d mirror %d: vt %d %.1f ms, we %s %.1f ms; apart %.2f (%d) %.2f (%d)\n", cut, inside, q * 90, m, (int)rc, t1 - t0, wrong ? wrong : "did it", t2 - t1, d0, m0, d1, m1);
        CFRelease(s);
    }
    printf("turn: %d as VideoToolbox does it\n", good);
    {   /* What it must leave to VideoToolbox. */
        VTPixelRotationSessionRef s;
        VTPixelRotationSessionCreate(NULL, &s);
        const CGRect part = CGRectMake(0, 0, 4032, 3024), all = CGRectMake(0, 0, 1728, 1296);
        CVPixelBufferRef other = NULL, tiny = make(800, 600);
        CVPixelBufferCreate(NULL, 1728, 1296, 'BGRA', NULL, &other);
        #define DECLINES(e) do { const char *w = (e); if (!w) bad++, printf("not declined: %s\n", #e); } while (0)
        DECLINES(turn_quickly(NULL, from, part, wide, all, true));
        DECLINES(turn_quickly(s, from, part, other, all, true));
        DECLINES(turn_quickly(s, from, CGRectMake(-9, 0, 4032, 3024), wide, all, true));
        DECLINES(turn_quickly(s, from, part, wide, CGRectMake(0, 0, 1800, 1296), true));
        DECLINES(turn_quickly(s, from, part, tiny, CGRectMake(0, 0, 800, 600), true));
        DECLINES(turn_quickly(s, from, CGRectNull, wide, all, true));
        CVBufferSetAttachment(wide, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);
        DECLINES(turn_quickly(s, from, part, wide, all, true));
        CFRelease(s), CFRelease(other), CFRelease(tiny);
    }
    /* Odd sizes, edges and guards: a flat picture stays flat, and nothing is written beside it. */
    srandom(7);
    for (int n = 0; n < 3000; n++) {
        const int bytes = 1 + n % 2, sw = 40 + random() % 200, sh = 40 + random() % 200, q = random() % 4;
        double pw = 24 + random() % (sw - 24), ph = 24 + random() % (sh - 24), px = (random() % 100) / 100. * (sw - pw), py = (random() % 100) / 100. * (sh - ph);
        int w = 8 + random() % 100, h = 8 + random() % 100; const int dw = q & 1 ? h : w, dh = q & 1 ? w : h;
        uint8_t *s = malloc((size_t)sw * bytes * sh); for (int i = 0; i < sw * sh; i++) for (int c = 0; c < bytes; c++) s[i * bytes + c] = c ? 77 : 200;
        const size_t ds = (size_t)dw * bytes + 5; uint8_t *d = malloc(ds * dh); memset(d, 9, ds * dh);
        Turn t; bool ok = turn_prepare(&t, (TurnPlane){ s, (size_t)sw * bytes, sw, sh, bytes }, (TurnRect){ px, py, pw, ph }, (TurnPlane){ d, ds, dw, dh, bytes }, q, random() & 1);
        const bool want = pw / w <= 3 && ph / h <= 3;
        if (ok != want) { bad++; printf("prepare %d for %g %g\n", ok, pw / w, ph / h); }
        if (ok) { int half = (t.high / 2) & ~7; turn_part(&t, 0, half), turn_part(&t, half, t.high), turn_done(&t);
            int wrong = 0; for (int y = 0; y < dh; y++) for (size_t x = 0; x < ds; x++) wrong += d[y * ds + x] != (x < (size_t)dw * bytes ? (x % bytes ? 77 : 200) : 9);
            if (wrong && bad++ < 5) printf("flat: %d wrong, %dx%d of %dx%d to %dx%d bytes %d turned %d\n", wrong, (int)pw, (int)ph, sw, sh, dw, dh, bytes, q); }
        free(s), free(d);
    }
    printf("%s\n", bad ? "FAILED" : "all ok"); return bad != 0;
} }
