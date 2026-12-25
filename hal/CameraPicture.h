/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* From the sensor's RAW10 (red first, black 64) to the pixel formats iOS asks for, and the exposure and white balance that go with it.
 * Plain C without the system's headers: package/tests/camera_picture.c runs it on the Mac.
 * Every pixel is made of the 2x2 window that starts at it: whatever its place in the pattern, the window has one red, two green and one
 * blue, so the picture keeps the sensor's 1600x1200 without a separate step for the missing colours. */
#ifndef CAMERA_PICTURE_H
#define CAMERA_PICTURE_H
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PICTURE_BLACK 64
#define PICTURE_MAX_WIDTH 4896u
#define PICTURE_MAX_SENSOR 2048u
#define PICTURE_FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
enum {
    PICTURE_420F = PICTURE_FOURCC('4', '2', '0', 'f'), PICTURE_420V = PICTURE_FOURCC('4', '2', '0', 'v'),
    PICTURE_X420 = PICTURE_FOURCC('x', '4', '2', '0'), PICTURE_XF20 = PICTURE_FOURCC('x', 'f', '2', '0'),
    PICTURE_BGRA = PICTURE_FOURCC('B', 'G', 'R', 'A'),
};

/* calm: the same picture after picture_calm(), in sixteenths, width values a line; NULL: the raw one is used. */
typedef struct { const uint8_t *raw; uint32_t width, height, stride; const uint16_t *calm; } PictureSource;

/* What the next frames are shown with. gain: 256 is 1. */
typedef struct { uint32_t red, blue; uint64_t exposure; } PictureLook;
#define PICTURE_LOOK_FIRST (PictureLook){ 480, 420, 2000 * 16 * 4 }
/* CameraHw.c: lines of 6.4 us in sixteenths of the gain; past 5214 lines (a 30th of a second) the gain grows, up to 16. */
#define PICTURE_EXPOSURE_MIN (16u * 16u)
#define PICTURE_EXPOSURE_MAX (5214u * 16u * 16u)

typedef struct {
    uint32_t format, width, height;
    bool matrix709;
    uint8_t *plane[2];
    size_t stride[2];
} PictureTarget;

static inline bool picture_supported(uint32_t format) {
    return format == PICTURE_420F || format == PICTURE_420V || format == PICTURE_X420 || format == PICTURE_XF20 || format == PICTURE_BGRA;
}

/* Linear light, 0..1023, to the display's curve in 1/1023: BT.709's, a little lifted in the shadows. */
static inline void picture_curve(uint16_t curve[1024]) {
    for (int i = 0; i < 1024; i++) {
        float v = (float)i / 1023.f, d = v < .018f ? 4.5f * v : 1.099f * powf(v, .45f) - .099f;
        curve[i] = (uint16_t)(1023.f * d + .5f);
    }
}

static inline void picture_unpack(const uint8_t *in, uint16_t *out, uint32_t width) {
    for (uint32_t x = 0; x + 4 <= width; x += 4, in += 5, out += 4) {
        out[0] = (uint16_t)(in[0] << 2 | (in[4] & 3));
        out[1] = (uint16_t)(in[1] << 2 | (in[4] >> 2 & 3));
        out[2] = (uint16_t)(in[2] << 2 | (in[4] >> 4 & 3));
        out[3] = (uint16_t)(in[3] << 2 | in[4] >> 6);
    }
}

static inline void picture_line(const uint8_t *raw, uint32_t stride, const uint16_t *calm, uint32_t row, uint16_t *out, uint32_t width) {
    if (!calm) picture_unpack(raw + (size_t)row * stride, out, width);
    else for (uint32_t x = 0; x < width; x++) out[x] = (uint16_t)((calm[(size_t)row * width + x] + 8) >> 4);
}

static inline int picture_clip(int v, int top) { return v < 0 ? 0 : v > top ? top : v; }

/* The grain, for blocks as bright as 16 * i above black, in sixteenths: light itself is grainy (about 4.7 electrons a step without gain), and
 * reading adds a little. Both grow with the gain. */
static inline void picture_grain(uint64_t exposure, uint16_t grain[64]) {
    float gain = (float)exposure / (5214.f * 16.f);
    if (gain < 1) gain = 1;
    for (int i = 0; i < 64; i++) grain[i] = (uint16_t)(16.f * sqrtf(.21f * gain * ((float)i * 16.f + 8.f) + .2f * gain * gain + .3f) + .5f);
}

/* Rows [from, to), both even, of the frames' running average, which keeps an eighth of each new frame; blocks of 8x2 that changed by more than
 * the grain take more of it, up to all, so what moves does not drag. frames: how many are in it (0: start again); scale (256 is 1): how much
 * longer this frame was exposed than the last. */
static __attribute__((unused)) void picture_calm(const PictureSource *in, uint16_t *calm, const uint16_t grain[64], uint32_t frames, uint32_t scale, uint32_t from, uint32_t to) {
    uint32_t width = in->width & ~7u;
    int least = frames < 7 ? 256 / ((int)frames + 1) : 32;
    uint16_t lines[2][PICTURE_MAX_SENSOR];
    if (in->width > PICTURE_MAX_SENSOR) return;
    for (uint32_t y = from; y + 1 < to + 1 && y + 1 < in->height; y += 2) {
        uint16_t *old[2] = { calm + (size_t)y * in->width, calm + (size_t)(y + 1) * in->width };
        for (uint32_t i = 0; i < 2; i++) {
            picture_unpack(in->raw + (size_t)(y + i) * in->stride, lines[i], in->width);
            if (!frames) for (uint32_t x = 0; x < in->width; x++) old[i][x] = (uint16_t)(lines[i][x] << 4);
            else if (scale != 256) for (uint32_t x = 0; x < in->width; x++) {
                int v = PICTURE_BLACK * 16 + (((old[i][x] - PICTURE_BLACK * 16) * (int)scale) >> 8);
                old[i][x] = (uint16_t)(v < 0 ? 0 : v > 16368 ? 16368 : v);
            }
        }
        if (!frames) continue;
        for (uint32_t x = 0; x < width; x += 8) {
            int d[16], sum = 0, all = 0, light = 0;
            for (uint32_t k = 0; k < 8; k++) d[k] = (lines[0][x + k] << 4) - old[0][x + k], d[8 + k] = (lines[1][x + k] << 4) - old[1][x + k];
            for (uint32_t k = 0; k < 8; k++) light += old[0][x + k] + old[1][x + k];
            for (uint32_t k = 0; k < 16; k++) sum += d[k], all += d[k] < 0 ? -d[k] : d[k];
            light = (light >> 8) - PICTURE_BLACK;
            /* Grain alone moves a block's mean by a quarter of itself, and the mean change of its pixels is 0.8 of it. */
            int g = grain[light < 0 ? 0 : light > 1008 ? 63 : light >> 4], shift = (sum < 0 ? -sum : sum) >> 4, change = all >> 4;
            int a = (shift * 4 - 3 * g) * 64 / g, b = (change * 4 - 5 * g) * 96 / g, take = a > b ? a : b;
            take = take < 0 ? least : take + least > 256 ? 256 : take + least;
            for (uint32_t k = 0; k < 8; k++) {
                old[0][x + k] = (uint16_t)(old[0][x + k] + ((d[k] * take + 128) >> 8));
                old[1][x + k] = (uint16_t)(old[1][x + k] + ((d[8 + k] * take + 128) >> 8));
            }
        }
    }
}

/* What the colours are made with: Y = kr R + kg G + kb B in 1/4096, with the range's scale; U and V from B - Y and R - Y. */
typedef struct { bool rgb; int yr, yg, yb, y0, ur, ug, ub, vr, vg, vb; } PictureColors;
static inline PictureColors picture_colors(const PictureTarget *out) {
    bool video = out->format == PICTURE_420V || out->format == PICTURE_X420;
    float kr = out->matrix709 ? .2126f : .299f, kb = out->matrix709 ? .0722f : .114f, kg = 1.f - kr - kb;
    float ys = video ? 876.f / 1023.f : 1.f, cs = video ? 896.f / 1023.f : 1.f;
    PictureColors m = { .rgb = out->format == PICTURE_BGRA, .yr = (int)(4096 * kr * ys + .5f), .yg = (int)(4096 * kg * ys + .5f), .yb = (int)(4096 * kb * ys + .5f), .y0 = video ? 64 : 0,
        .ur = (int)(-2048 * kr / (1 - kb) * cs), .ug = (int)(-2048 * kg / (1 - kb) * cs), .vg = (int)(-2048 * kg / (1 - kr) * cs), .vb = (int)(-2048 * kb / (1 - kr) * cs) };
    m.ub = -m.ur - m.ug, m.vr = -m.vg - m.vb;
    return m;
}

/* A line of the sensor's picture in the target's colours, at the target's width: brightness and the two colours, or red, green and blue. */
typedef struct { uint32_t row; uint16_t part[3][PICTURE_MAX_WIDTH]; } PictureLine;
typedef struct { uint16_t at[PICTURE_MAX_WIDTH]; uint16_t part[PICTURE_MAX_WIDTH]; } PictureSteps;    /* the value before a place, and how far it is to the next, in 1/256 */

static inline void picture_steps(PictureSteps *s, uint32_t width, uint32_t values) {
    for (uint32_t x = 0; x < width; x++) {
        /* The middle of a target's value in the source's. */
        int64_t p = (int64_t)(2 * x + 1) * values * 128 / width - 128;
        p = p < 0 ? 0 : p > (int64_t)(values - 1) * 256 ? (int64_t)(values - 1) * 256 : p;
        s->at[x] = (uint16_t)(p >> 8), s->part[x] = (uint16_t)(p & 255);
    }
}
static inline void picture_stretch(const uint16_t *restrict in, uint16_t *restrict out, const PictureSteps *restrict s, uint32_t width) {
    for (uint32_t x = 0; x < width; x++) {
        const uint16_t *p = in + s->at[x];
        out[x] = (uint16_t)((p[0] * (256u - s->part[x]) + p[1] * (uint32_t)s->part[x] + 128) >> 8);
    }
}

/* Row `row` from `left`, `count` windows. Colour is smoothed over five pairs of windows and with the line above, brightness is not: the eye
 * takes grain in the colour for spots, and does not miss the sharpness there. */
static void picture_line_of(const PictureSource *in, const PictureLook *look, const uint16_t curve[1024], const PictureColors *m, uint32_t row, uint32_t left, uint32_t count,
                            const PictureLine *above, PictureLine *out, const PictureSteps *wide, uint32_t width, const PictureSteps *half) {
    uint16_t lines[2][PICTURE_MAX_SENSOR], value[3][PICTURE_MAX_SENSOR + 1];
    int16_t us[PICTURE_MAX_SENSOR / 2 + 5], vs[PICTURE_MAX_SENSOR / 2 + 5];
    picture_line(in->raw, in->stride, in->calm, row, lines[0], in->width);
    picture_line(in->raw, in->stride, in->calm, row + 1, lines[1], in->width);
    /* The line with red in the window, and the one with blue. */
    const uint16_t *rl = lines[row & 1], *bl = lines[~row & 1];
    for (uint32_t x = 0; x < count; x++) {
        uint32_t c = left + x, odd = c & 1, rc = c + odd, gc = c + 1 - odd;
        int r = rl[rc] - PICTURE_BLACK, b = bl[gc] - PICTURE_BLACK, g = ((rl[gc] + bl[rc]) >> 1) - PICTURE_BLACK;
        /* A clipped green with gains on the others would turn highlights pink: white stays white. */
        r = picture_clip((int)(r * (int)look->red) >> 8, 959), b = picture_clip((int)(b * (int)look->blue) >> 8, 959), g = picture_clip(g, 959);
        /* The sensor's colours overlap; this pulls them apart. The rows add up to 1, so grey stays grey. */
        int r1 = (r * 410 - g * 118 - b * 36) >> 8, g1 = (g * 384 - r * 74 - b * 54) >> 8, b1 = (b * 420 - g * 138 - r * 26) >> 8;
        r = curve[picture_clip(r1 * 273 >> 8, 1023)], g = curve[picture_clip(g1 * 273 >> 8, 1023)], b = curve[picture_clip(b1 * 273 >> 8, 1023)];
        if (m->rgb) { value[0][x] = (uint16_t)r, value[1][x] = (uint16_t)g, value[2][x] = (uint16_t)b; continue; }
        value[0][x] = (uint16_t)picture_clip(m->y0 + ((m->yr * r + m->yg * g + m->yb * b + 2048) >> 12), 1023);
        if (!(x & 1)) us[x / 2 + 2] = (int16_t)((m->ur * r + m->ug * g + m->ub * b + 2048) >> 12), vs[x / 2 + 2] = (int16_t)((m->vr * r + m->vg * g + m->vb * b + 2048) >> 12);
    }
    uint32_t pairs = (count + 1) / 2;
    if (!m->rgb) {
        us[0] = us[1] = us[2], vs[0] = vs[1] = vs[2];
        us[pairs + 2] = us[pairs + 3] = us[pairs + 1], vs[pairs + 2] = vs[pairs + 3] = vs[pairs + 1];
        for (uint32_t x = 0; x < pairs; x++) {
            value[1][x] = (uint16_t)picture_clip(512 + ((us[x] + us[x + 4] + 2 * (us[x + 1] + us[x + 2] + us[x + 3]) + 4) >> 3), 1023);
            value[2][x] = (uint16_t)picture_clip(512 + ((vs[x] + vs[x + 4] + 2 * (vs[x + 1] + vs[x + 2] + vs[x + 3]) + 4) >> 3), 1023);
        }
    }
    value[0][count] = value[0][count - 1];
    for (int i = 1; i < 3; i++) value[i][m->rgb ? count : pairs] = value[i][(m->rgb ? count : pairs) - 1];
    picture_stretch(value[0], out->part[0], wide, width);
    for (int i = 1; i < 3; i++) {
        picture_stretch(value[i], out->part[i], m->rgb ? wide : half, m->rgb ? width : width / 2);
        if (above && !m->rgb) for (uint32_t x = 0; x < width / 2; x++) out->part[i][x] = (uint16_t)((out->part[i][x] + above->part[i][x] + 1) >> 1);
    }
    out->row = row;
}

/* Rows [from, to) of the target, both even. The part of the sensor's picture with the target's shape is used, as large as possible;
 * zoom (256 is 1) takes less of it. curve: picture_curve(). The colours are made once for each value of the sensor and then stretched: iOS
 * asks for 12 million pixels, and the sensor gives 2 million. About 160 KiB of stack. */
static __attribute__((unused)) void picture_rows(const PictureSource *in, const PictureLook *look, uint32_t zoom, const uint16_t curve[1024], const PictureTarget *out,
                         uint32_t from, uint32_t to) {
    uint32_t w = out->width, h = out->height, cw = in->width - 1, ch = in->height - 1;
    if (!w || !h || w > PICTURE_MAX_WIDTH || in->width > PICTURE_MAX_SENSOR || zoom < 256) return;
    if ((uint64_t)cw * h > (uint64_t)ch * w) cw = (uint32_t)((uint64_t)ch * w / h); else ch = (uint32_t)((uint64_t)cw * h / w);
    cw = cw * 256 / zoom, ch = ch * 256 / zoom;
    if (cw < 2 || ch < 2) return;
    uint32_t left = (in->width - 1 - cw) / 2, top = (in->height - 1 - ch) / 2;
    PictureColors m = picture_colors(out);
    bool ten = out->format == PICTURE_X420 || out->format == PICTURE_XF20;
    PictureSteps wide, half;
    picture_steps(&wide, w, cw), picture_steps(&half, w / 2, (cw + 1) / 2);
    PictureLine store[2], *a = &store[0], *b = &store[1];
    a->row = b->row = UINT32_MAX;
    for (uint32_t y = from; y < to && y < h; y++) {
        int64_t p = (int64_t)(2 * y + 1) * ch * 128 / h - 128;
        p = p < 0 ? 0 : p > (int64_t)(ch - 1) * 256 ? (int64_t)(ch - 1) * 256 : p;
        uint32_t row = top + (uint32_t)(p >> 8), next = row + 1 < top + ch ? row + 1 : row, part = (uint32_t)(p & 255), rest = 256 - part;
        if (a->row != row) {
            if (b->row == row) { PictureLine *t = a; a = b, b = t; }
            else {
                /* So that the first line's colour is smoothed as in the part above this one. */
                bool fresh = a->row == UINT32_MAX && row > top;
                if (fresh) picture_line_of(in, look, curve, &m, row - 1, left, cw, NULL, b, &wide, w, &half);
                picture_line_of(in, look, curve, &m, row, left, cw, b->row != UINT32_MAX ? b : NULL, a, &wide, w, &half);
            }
        }
        const PictureLine *second = a;
        if (part && next != row) {
            if (b->row != next) picture_line_of(in, look, curve, &m, next, left, cw, a, b, &wide, w, &half);
            second = b;
        }
        uint8_t *to_first = out->plane[0] + y * out->stride[0], *to_second = m.rgb || (y & 1) ? NULL : out->plane[1] + (size_t)(y / 2) * out->stride[1];
#define PICTURE_MIX(i, x) ((a->part[i][x] * rest + second->part[i][x] * part + 128) >> 8)
        if (m.rgb) for (uint32_t x = 0; x < w; x++) {
            uint8_t *q = to_first + 4 * x;
            q[0] = (uint8_t)(PICTURE_MIX(2, x) >> 2), q[1] = (uint8_t)(PICTURE_MIX(1, x) >> 2), q[2] = (uint8_t)(PICTURE_MIX(0, x) >> 2), q[3] = 255;
        } else if (ten) for (uint32_t x = 0; x < w; x++) ((uint16_t *)(void *)to_first)[x] = (uint16_t)(PICTURE_MIX(0, x) << 6);
        else for (uint32_t x = 0; x < w; x++) to_first[x] = (uint8_t)(PICTURE_MIX(0, x) >> 2);
        if (to_second && ten) for (uint32_t x = 0; x < w / 2; x++) ((uint16_t *)(void *)to_second)[2 * x] = (uint16_t)(PICTURE_MIX(1, x) << 6), ((uint16_t *)(void *)to_second)[2 * x + 1] = (uint16_t)(PICTURE_MIX(2, x) << 6);
        else if (to_second) for (uint32_t x = 0; x < w / 2; x++) to_second[2 * x] = (uint8_t)(PICTURE_MIX(1, x) >> 2), to_second[2 * x + 1] = (uint8_t)(PICTURE_MIX(2, x) >> 2);
#undef PICTURE_MIX
    }
}

/* One colour everywhere: for a camera this phone's driver does not have yet. */
static inline void picture_plain(const PictureTarget *out) {
    bool ten = out->format == PICTURE_X420 || out->format == PICTURE_XF20;
    for (uint32_t y = 0; y < out->height; y++) {
        uint8_t *row = out->plane[0] + y * out->stride[0], *chroma = out->format == PICTURE_BGRA || (y & 1) ? NULL : out->plane[1] + (size_t)(y / 2) * out->stride[1];
        if (out->format == PICTURE_BGRA) for (uint32_t x = 0; x < out->width; x++) { uint8_t *p = row + 4 * x; p[0] = p[1] = p[2] = 48, p[3] = 255; }
        else if (ten) for (uint32_t x = 0; x < out->width; x++) ((uint16_t *)(void *)row)[x] = 220 << 6;
        else memset(row, 55, out->width);
        if (chroma && ten) for (uint32_t x = 0; x < (out->width & ~1u); x++) ((uint16_t *)(void *)chroma)[x] = 512 << 6;
        else if (chroma) memset(chroma, 128, out->width & ~1u);
    }
}

/* Looks at 64x48 places of a frame taken with `exposure` and moves the look towards a middle grey and a neutral average. The driver's
 * frames say what they were exposed with, so the two frames a change takes do not make it swing. *mean: green above black, 0..959. */
static inline void picture_judge(const PictureSource *in, uint64_t exposure, PictureLook *look, uint32_t *mean) {
    uint64_t light = 0, red = 0, green = 0, blue = 0;
    uint32_t places = 0, clipped = 0, coloured = 0;
    for (uint32_t j = 0; j < 48; j++)
        for (uint32_t i = 0; i < 64; i++) {
            uint32_t x = ((2 * i + 1) * in->width / 128) & ~3u, y = ((2 * j + 1) * in->height / 96) & ~1u;
            const uint8_t *a = in->raw + (size_t)y * in->stride + x / 4 * 5, *b = a + in->stride;
            int r = (a[0] << 2) - PICTURE_BLACK, g = ((a[1] + b[0]) << 1) - PICTURE_BLACK, u = (b[1] << 2) - PICTURE_BLACK;
            r = r < 0 ? 0 : r, g = g < 0 ? 0 : g, u = u < 0 ? 0 : u;
            /* The middle counts twice. */
            uint32_t weight = i >= 16 && i < 48 && j >= 12 && j < 36 ? 2 : 1;
            light += (uint64_t)g * weight, places += weight;
            if (g > 900) clipped += weight;
            if (g > 24 && g < 800 && r < 900 && u < 900) red += (uint64_t)r, green += (uint64_t)g, blue += (uint64_t)u, coloured++;
        }
    uint32_t now = (uint32_t)(light / places);
    if (mean) *mean = now;
    if (exposure) {
        /* 150 of 959 is what a picture of ordinary things averages to with 18% grey in the middle of the curve. */
        uint32_t want = clipped * 12 > places ? 95 : 150, ratio = want * 256 / (now ? now : 1);
        if (ratio > 1024) ratio = 1024;
        if (ratio < 64) ratio = 64;
        if (ratio < 236 || ratio > 279) {
            uint64_t next = exposure * (ratio + 256) / 512;
            look->exposure = next < PICTURE_EXPOSURE_MIN ? PICTURE_EXPOSURE_MIN : next > PICTURE_EXPOSURE_MAX ? PICTURE_EXPOSURE_MAX : next;
        } else look->exposure = exposure;
    }
    if (coloured > 200 && red && blue) {
        int r = picture_clip((int)(green * 256 / red), 1024), b = picture_clip((int)(green * 256 / blue), 1024);
        r = r < 256 ? 256 : r, b = b < 256 ? 256 : b;
        look->red = (uint32_t)((int)look->red + (r - (int)look->red) / 8), look->blue = (uint32_t)((int)look->blue + (b - (int)look->blue) / 8);
    }
}
#endif
