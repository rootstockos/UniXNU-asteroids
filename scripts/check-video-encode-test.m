// SPDX-License-Identifier: BSD-2-Clause-Patent
// Checks the kernel's encode test (package/VideoEncodeTest.cpp) on the Mac: every coded tile is decoded by VideoToolbox in a session of its
// own, with the parameter sets that came with its run's first tile, and compared with the picture the phone drew (VideoEncodeTest.h).
//
//   clang -fobjc-arc -O2 -Wall -Ipackage scripts/check-video-encode-test.m -o check-video-encode-test -framework Foundation \
//       -framework CoreMedia -framework CoreVideo -framework VideoToolbox
//   check-video-encode-test video-encode.bin [PREFIX]    (PREFIX.runN.nv12: the decoded picture; the exit status is 0 when all is well)
//   check-video-encode-test --make FILE                  the same file from the Mac's own encoder, to check this program
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include "VideoEncodeTest.h"

enum {Tile = VideoEncodeTile, Slices = 0xffffff, Idr = 1 << 19 | 1 << 20, GoodDb = 30};

static void die(NSString *why) {fprintf(stderr, "%s\n", why.UTF8String); exit(2);}

// The NAL units of an Annex B unit, without start codes and trailing zeros.
static NSArray<NSData *> *split(const uint8_t *p, size_t n)
{
    NSMutableArray *all = [NSMutableArray new];
    size_t from = SIZE_MAX;
    for (size_t i = 0; i <= n; ++i) {
        const bool start = i + 3 <= n && !p[i] && !p[i + 1] && p[i + 2] == 1;
        if (!start && i < n) continue;
        if (from != SIZE_MAX) {
            size_t end = i;
            while (end > from && !p[end - 1]) --end;
            if (end > from + 2) [all addObject:[NSData dataWithBytes:p + from length:end - from]];
        }
        if (start) {from = i + 3; i += 2;}
    }
    return all;
}
static unsigned typeOf(NSData *nal) {return ((const uint8_t *)nal.bytes)[0] >> 1 & 63;}

static CMVideoFormatDescriptionRef formatOf(NSArray<NSData *> *sets)
{
    const uint8_t *bytes[16]; size_t sizes[16]; size_t n = 0;
    for (NSData *d in sets) if (n < 16) {bytes[n] = d.bytes; sizes[n++] = d.length;}
    CMVideoFormatDescriptionRef f = NULL;
    return n && !CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, bytes, sizes, 4, NULL, &f) ? f : NULL;
}
static void decoded(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime at, CMTime length)
{
    if (!status && image) *(CVImageBufferRef *)context = CVBufferRetain(image);
}
// One tile alone in a new session; its NV12 bytes as the phone's picture has them.
static OSStatus decode(CMVideoFormatDescriptionRef format, NSArray<NSData *> *nals, uint8_t *to)
{
    NSMutableData *data = [NSMutableData new];
    for (NSData *nal in nals) {
        if (typeOf(nal) >= 32) continue;
        const uint32_t size = CFSwapInt32HostToBig((uint32_t)nal.length);
        [data appendBytes:&size length:4];
        [data appendData:nal];
    }
    if (!data.length) return -1;
    CVImageBufferRef image = NULL;
    VTDecompressionOutputCallbackRecord callback = {decoded, &image};
    VTDecompressionSessionRef session = NULL;
    NSDictionary *want = @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)};
    OSStatus status = VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)want, &callback, &session);
    if (status) return status;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    const size_t size = data.length;
    status = CMBlockBufferCreateWithMemoryBlock(NULL, data.mutableBytes, size, kCFAllocatorNull, NULL, 0, size, 0, &block);
    if (!status) status = CMSampleBufferCreateReady(NULL, block, format, 1, 0, NULL, 1, &size, &sample);
    if (!status) status = VTDecompressionSessionDecodeFrame(session, sample, 0, NULL, NULL);
    if (!status) status = VTDecompressionSessionWaitForAsynchronousFrames(session);
    if (!status && !image) status = -2;
    if (!status && (CVPixelBufferGetWidth(image) != Tile || CVPixelBufferGetHeight(image) != Tile)) status = -3;
    if (!status) {
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        for (unsigned plane = 0; plane < 2; ++plane) {
            const uint8_t *from = CVPixelBufferGetBaseAddressOfPlane(image, plane);
            for (unsigned y = 0; y < (plane ? Tile / 2 : Tile); ++y, to += Tile) memcpy(to, from + y * CVPixelBufferGetBytesPerRowOfPlane(image, plane), Tile);
        }
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    }
    if (image) CVBufferRelease(image);
    if (sample) CFRelease(sample);
    if (block) CFRelease(block);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    return status;
}
static double decibels(const uint8_t *a, const uint8_t *b, size_t n)
{
    double sum = 0;
    for (size_t i = 0; i < n; ++i) sum += (a[i] - b[i]) * (a[i] - b[i]);
    return sum ? 10 * log10(255. * 255 * n / sum) : 99;
}

static int check(NSData *file, NSString *prefix)
{
    const VideoEncodeHeader *h = file.bytes;
    if (file.length < sizeof *h || memcmp(h->magic, "IRE1", 4) || h->version != 1) die(@"not an encode test's file");
    if (h->tile != Tile || h->columns != VideoEncodeColumns || h->rows != VideoEncodeRows || h->runs > VideoEncodeMaxRuns || h->units > VideoEncodeMaxUnits ||
        file.length < sizeof *h + h->runs * sizeof(VideoEncodeRun) + h->units * sizeof(VideoEncodeUnit) + (uint64_t)h->bytes) die(@"a damaged file");
    const VideoEncodeRun *runs = (const void *)(h + 1);
    const VideoEncodeUnit *units = (const void *)(runs + h->runs);
    const uint8_t *data = (const void *)(units + h->units);
    printf("QP %u, %u runs, %u coded tiles, %u bytes\n", h->qp, h->runs, h->units, h->bytes);
    bool good = false;
    for (unsigned n = 0; n < h->runs; ++n) @autoreleasepool {
        const VideoEncodeRun *r = &runs[n];
        printf("\nrun %u: setup %u, %u tiles%s: step %u, error %d, firmware %#x, %u error flags; %u coded in %.1f ms (%.2f ms a tile)\n", n + 1, r->setup, r->tiles,
               r->forced ? ", a sync frame asked for each" : "", r->step, (int)r->rc, r->firmware, r->errors, r->got, r->microseconds / 1e3,
               r->got ? r->microseconds / 1e3 / r->got : 0.);
        CMVideoFormatDescriptionRef format = NULL;
        NSArray<NSData *> *sets = nil;
        NSMutableData *picture = [NSMutableData dataWithLength:(NSUInteger)Tile * VideoEncodeColumns * Tile * VideoEncodeRows * 3 / 2];
        uint8_t *source = malloc(VideoEncodeTileBytes), *result = malloc(VideoEncodeTileBytes);
        unsigned right = 0, seen = 0, idr = 0, other = 0, bytes = 0;
        uint64_t have = 0;
        double worst = 99, sum = 0;
        for (unsigned i = 0; i < h->units; ++i) {
            const VideoEncodeUnit *u = &units[i];
            if (u->run != n) continue;
            if (u->tile >= VideoEncodeTiles || u->offset > h->bytes || u->size > h->bytes - u->offset) die(@"a damaged table");
            ++seen; bytes += u->size;
            NSArray<NSData *> *nals = split(data + u->offset, u->size);
            NSMutableArray<NSData *> *own = [NSMutableArray new];
            NSMutableString *types = [NSMutableString new];
            bool onlyIdr = true, slice = false;
            for (NSData *nal in nals) {
                const unsigned type = typeOf(nal);
                [types appendFormat:@"%s%u", types.length ? " " : "", type];
                if (type >= 32 && type <= 34) [own addObject:nal];
                if (type < 32) {slice = true; if (type != 19 && type != 20) onlyIdr = false;}
            }
            if (slice && onlyIdr) ++idr;
            if (own.count && !sets) {
                sets = own;
                format = formatOf(sets);
                if (!format) printf("  the parameter sets do not parse\n");
                else {
                    NSNumber *full = CFBridgingRelease(CFRetain(CMFormatDescriptionGetExtension(format, kCMFormatDescriptionExtension_FullRangeVideo) ?: (CFTypeRef)kCFNull));
                    const CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format);
                    printf("  parameter sets: %lu, %dx%d, full range %s\n", (unsigned long)sets.count, d.width, d.height,
                           [full isKindOfClass:NSNumber.class] ? full.boolValue ? "yes" : "no" : "not said");
                }
            } else if (own.count && ![own isEqual:sets]) ++other;
            const OSStatus status = format ? decode(format, nals, result) : -4;
            double luma = 0, chroma = 0;
            if (!status) {
                videoEncodeDraw(u->tile, source);
                luma = decibels(source, result, Tile * Tile);
                chroma = decibels(source + Tile * Tile, result + Tile * Tile, Tile * Tile / 2);
                if (luma < worst) worst = luma;
                sum += luma;
                if (luma >= GoodDb && chroma >= GoodDb && !(have >> u->tile & 1)) {++right; have |= 1ull << u->tile;}
                const unsigned x = u->tile % VideoEncodeColumns, y = u->tile / VideoEncodeColumns, stride = Tile * VideoEncodeColumns;
                uint8_t *to = picture.mutableBytes, *half = to + (size_t)stride * Tile * VideoEncodeRows;
                for (unsigned k = 0; k < Tile; ++k) memcpy(to + (size_t)stride * (y * Tile + k) + x * Tile, result + k * Tile, Tile);
                for (unsigned k = 0; k < Tile / 2; ++k) memcpy(half + (size_t)stride * (y * Tile / 2 + k) + x * Tile, result + (Tile + k) * Tile, Tile);
            }
            if (status || luma < GoodDb || chroma < GoodDb || seen <= 3)
                printf("  tile %2u: %6u bytes, NAL units %s, %u to %u us, %s luma %.1f dB, chroma %.1f dB\n", u->tile, u->size, types.UTF8String, u->fed, u->done,
                       status ? [NSString stringWithFormat:@"does not decode (%d),", (int)status].UTF8String : "decoded,", luma, chroma);
        }
        const bool whole = right == r->tiles && seen == r->tiles && idr == r->tiles && !other && !r->step && !r->errors;
        printf("  %u of %u tiles right, %u IDR, %u with other parameter sets, %u bytes; luma %.1f dB at worst, %.1f dB on average: %s\n", right, r->tiles, idr, other,
               bytes, worst, seen ? sum / seen : 0., whole ? "good" : "NOT GOOD");
        if (whole && r->tiles == VideoEncodeTiles) {
            good = true;
            printf("  the picture took %.1f ms, %s the 300 ms wanted\n", r->microseconds / 1e3, r->microseconds < 300000 ? "less than" : "MORE THAN");
        }
        if (prefix && r->tiles == VideoEncodeTiles) {
            NSString *path = [NSString stringWithFormat:@"%@.run%u.nv12", prefix, n + 1];
            [picture writeToFile:path atomically:NO];
            printf("  %s: %ux%u NV12, full range\n", path.UTF8String, Tile * VideoEncodeColumns, Tile * VideoEncodeRows);
        }
        if (format) CFRelease(format);
        free(source); free(result);
    }
    printf("\n%s\n", good ? "The VPU coded the 48 tiles of a photo right." : "No run of 48 tiles is right.");
    return good ? 0 : 1;
}

// The Mac's encoder in the phone's place: the same picture and file.
static NSMutableArray<NSData *> *gCoded;
static void coded(void *context, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    static const uint8_t start[4] = {0, 0, 0, 1};
    if (status || !sample) die(@"the Mac's encoder failed");
    NSMutableData *unit = [NSMutableData new];
    if (!gCoded.count) {
        size_t n = 0;
        CMFormatDescriptionRef f = CMSampleBufferGetFormatDescription(sample);
        for (size_t i = 0; !i || i < n; ++i) {
            const uint8_t *p; size_t size;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, i, &p, &size, &n, NULL)) die(@"no parameter sets");
            [unit appendBytes:start length:4];
            [unit appendBytes:p length:size];
        }
    }
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    NSMutableData *data = [NSMutableData dataWithLength:CMBlockBufferGetDataLength(block)];
    CMBlockBufferCopyDataBytes(block, 0, data.length, data.mutableBytes);
    const uint8_t *p = data.bytes;
    for (size_t at = 0; at + 4 <= data.length;) {
        const uint32_t size = (uint32_t)p[at] << 24 | p[at + 1] << 16 | p[at + 2] << 8 | p[at + 3];
        [unit appendBytes:start length:4];
        [unit appendBytes:p + at + 4 length:size];
        at += 4 + size;
    }
    [gCoded addObject:unit];
}
static int make(NSString *path)
{
    gCoded = [NSMutableArray new];
    VTCompressionSessionRef session = NULL;
    if (VTCompressionSessionCreate(NULL, Tile, Tile, kCMVideoCodecType_HEVC, NULL, NULL, NULL, coded, NULL, &session)) die(@"no encoder");
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(session, kVTCompressionPropertyKey_Quality, (__bridge CFTypeRef)@0.8);
    uint8_t *source = malloc(VideoEncodeTileBytes);
    for (unsigned i = 0; i < VideoEncodeTiles; ++i) @autoreleasepool {
        CVPixelBufferRef image = NULL;
        if (CVPixelBufferCreate(NULL, Tile, Tile, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &image)) die(@"no picture buffer");
        videoEncodeDraw(i, source);
        CVPixelBufferLockBaseAddress(image, 0);
        const uint8_t *from = source;
        for (unsigned plane = 0; plane < 2; ++plane) {
            uint8_t *to = CVPixelBufferGetBaseAddressOfPlane(image, plane);
            for (unsigned y = 0; y < (plane ? Tile / 2 : Tile); ++y, from += Tile) memcpy(to + y * CVPixelBufferGetBytesPerRowOfPlane(image, plane), from, Tile);
        }
        CVPixelBufferUnlockBaseAddress(image, 0);
        NSDictionary *key = @{(id)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES};
        if (VTCompressionSessionEncodeFrame(session, image, CMTimeMake(i, 30), kCMTimeInvalid, (__bridge CFDictionaryRef)key, NULL, NULL)) die(@"a tile was refused");
        CVPixelBufferRelease(image);
    }
    VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    if (gCoded.count != VideoEncodeTiles) die(@"tiles are missing");
    VideoEncodeHeader h = {.magic = {'I', 'R', 'E', '1'}, .version = 1, .tile = Tile, .columns = VideoEncodeColumns, .rows = VideoEncodeRows, .runs = 1, .units = VideoEncodeTiles};
    VideoEncodeRun r = {.tiles = VideoEncodeTiles, .got = VideoEncodeTiles, .microseconds = 1};
    NSMutableData *units = [NSMutableData new], *data = [NSMutableData new], *file = [NSMutableData new];
    for (unsigned i = 0; i < VideoEncodeTiles; ++i) {
        VideoEncodeUnit u = {.tile = i, .offset = (uint32_t)data.length, .size = (uint32_t)gCoded[i].length};
        [units appendBytes:&u length:sizeof u];
        [data appendData:gCoded[i]];
    }
    h.bytes = (uint32_t)data.length;
    [file appendBytes:&h length:sizeof h];
    [file appendBytes:&r length:sizeof r];
    [file appendData:units];
    [file appendData:data];
    free(source);
    return [file writeToFile:path atomically:NO] ? 0 : 2;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "--make")) return make(@(argv[2]));
        if (argc != 2 && argc != 3) die(@"usage: check-video-encode-test FILE [PREFIX] | --make FILE");
        NSData *file = [NSData dataWithContentsOfFile:@(argv[1])];
        if (!file) die(@"cannot read the file");
        return check(file, argc == 3 ? @(argv[2]) : nil);
    }
}
