/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The kernel's encode test (VideoEncodeTest.cpp) and the Mac program that checks its result (scripts/check-video-encode-test.m): the
 * picture both draw and the file the phone hands over. The picture is what iOS cuts a 12 megapixel HEIC photo into: 4032x3024 padded to
 * whole 512x512 tiles, 8 by 6, each an intra picture of its own that uses the same parameter sets. */
#ifndef VIDEO_ENCODE_TEST_H
#define VIDEO_ENCODE_TEST_H
#include <stddef.h>
#include <stdint.h>

enum {
    VideoEncodeTile = 512, VideoEncodeColumns = 8, VideoEncodeRows = 6, VideoEncodeTiles = VideoEncodeColumns * VideoEncodeRows,
    VideoEncodeTileBytes = VideoEncodeTile * VideoEncodeTile * 3 / 2,   /* NV12, full range */
    VideoEncodeMaxRuns = 8, VideoEncodeMaxUnits = VideoEncodeMaxRuns + 3 * VideoEncodeTiles,
    VideoEncodeGeneration = (int)(0x80000000u | 0x4845u),   /* its mark in the log's export region: a RAM dump, "EH" */
};
/* Little endian: the header, `runs` runs, `units` units, then the units' bytes in Annex B form. */
typedef struct VideoEncodeHeader {char magic[4]; uint32_t version, tile, columns, rows, qp, runs, units, bytes, reserved[7];} VideoEncodeHeader;   /* "IRE1", 1 */
typedef struct VideoEncodeRun {
    uint32_t tiles;                /* the tiles asked for, from tile 0 on */
    uint32_t forced;               /* 1: a sync frame was requested before each tile */
    uint32_t got, idr, sets, errors;   /* coded tiles; those of IDR slices alone; units with parameter sets; buffers with the error flag */
    uint32_t step, rc, firmware;   /* the step that failed (0 none), its error, the firmware's error code */
    uint32_t microseconds;         /* the first tile's copy to the last tile's coded bytes */
    uint32_t firstUnit;
    uint32_t setup;                /* the settings beyond the pinned driver's: QcomIrisEncode* (QcomIrisSession.h) */
} VideoEncodeRun;
/* nals: a bit per NAL unit type, 0 to 23 as they are and the parameter sets, 32 to 34, as 24 to 26; fed, done: microseconds of the run */
typedef struct VideoEncodeUnit {uint32_t run, tile, offset, size, flags, nals, fed, done;} VideoEncodeUnit;

/* The picture, by integers alone so both sides draw the same: a slow gradient, rings, blocks with hard edges, fine lines, and a little
 * noise; black and white stripes in the last tile, for the full range. */
static inline uint32_t videoEncodeNoise(uint32_t x, uint32_t y)
{
    uint32_t h = x * 0x9e3779b1u ^ y * 0x85ebca77u;
    h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12;
    return h;
}
static inline uint8_t videoEncodeLuma(uint32_t x, uint32_t y)
{
    const uint32_t column = x / VideoEncodeTile, row = y / VideoEncodeTile;
    if (column == VideoEncodeColumns - 1 && row == VideoEncodeRows - 1) return (x >> 5) & 1 ? 255 : 0;
    uint32_t v = 48 + x * 96 / (VideoEncodeColumns * VideoEncodeTile) + y * 48 / (VideoEncodeRows * VideoEncodeTile);
    const int32_t dx = (int32_t)x - 1900, dy = (int32_t)y - 1300;
    const uint32_t ring = ((uint32_t)(dx * dx + dy * dy) >> 11) & 127;
    v += (ring < 64 ? ring : 127 - ring) / 2;
    if (((x >> 7) + (y >> 6)) % 5 == 0) v += 24;
    if ((column + row) % 3 != 2 && (x + 2 * y) % 23 < 3) v -= 32;
    return (uint8_t)(v + videoEncodeNoise(x, y) % 5);
}
static inline uint8_t videoEncodeChroma(uint32_t x, uint32_t y, unsigned cr)   /* x, y: of the half size plane */
{
    const uint32_t w = VideoEncodeColumns * VideoEncodeTile / 2, h = VideoEncodeRows * VideoEncodeTile / 2;
    const uint32_t v = cr ? 160 - x * 64 / w : 96 + y * 64 / h;
    return (uint8_t)(v + (((x >> 6) + (y >> 5)) % 4 == 0 ? 16 : 0));
}
static inline void videoEncodeDraw(unsigned tile, uint8_t *nv12)
{
    const uint32_t x0 = tile % VideoEncodeColumns * VideoEncodeTile, y0 = tile / VideoEncodeColumns * VideoEncodeTile;
    for (uint32_t y = 0; y < VideoEncodeTile; ++y)
        for (uint32_t x = 0; x < VideoEncodeTile; ++x) *nv12++ = videoEncodeLuma(x0 + x, y0 + y);
    for (uint32_t y = 0; y < VideoEncodeTile / 2; ++y)
        for (uint32_t x = 0; x < VideoEncodeTile / 2; ++x) {
            *nv12++ = videoEncodeChroma(x0 / 2 + x, y0 / 2 + y, 0);
            *nv12++ = videoEncodeChroma(x0 / 2 + x, y0 / 2 + y, 1);
        }
}
#ifdef __cplusplus
/* One tile, then the 48 of a picture, on the ready VPU platform; the coded tiles go to the log's export region. True when every tile was
 * coded without an error. summary: the result in one line. */
bool videoEncodeTest(char *summary, size_t size);
#endif
#endif
