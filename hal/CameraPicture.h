/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* From the sensor's RAW10 (red first, black 64) to the pixel formats iOS asks for, and the exposure and white balance that go with it.
 * Plain C without the system's headers: package/tests/camera_picture.c runs it on the Mac.
 * Every pixel is made of the 2x2 window that starts at it: whatever its place in the pattern, the window has one red, two green and one
 * blue, so the picture keeps the sensor's 1600x1200 without a separate step for the missing colours. The frames of the larger sensors are
 * first made half as wide and high (picture_halve()). */
#ifndef CAMERA_PICTURE_H
#define CAMERA_PICTURE_H
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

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

/* What the next frames are shown with. gain: 256 is 1. judged: how often picture_judge() saw colours, up to 8; 0: what it sees is right at once. held: the
 * gains are another camera's, made fit for this one (CameraTint.h), and right for what is seen now, whatever that averages to. So the average
 * only says how the light changes from here on, and by, the difference between the two, fades: half of it in some 15 seconds. 0 is no difference.
 * exposure may be more than the sensor can do, up to `most` times that (0: not): the rest is lift, what the picture is made brighter by; 0 is 1. */
typedef struct { float red, blue; uint64_t exposure; uint32_t judged; bool held; float by[2], most, lift; } PictureLook;
#define PICTURE_LOOK_FIRST (PictureLook){ .red = 480, .blue = 420, .exposure = 2000 * 16 * 4 }
/* CameraHw.c: lines of 6.4 us in sixteenths of the gain; past 5214 lines (a 30th of a second) the gain grows, up to 16. */
#define PICTURE_EXPOSURE_MIN (16u * 16u)
#define PICTURE_EXPOSURE_MAX (5214u * 16u * 16u)
/* What the sensor does of it, and the lift of a frame that was taken with `exposure`: on the way there none, or it would be too bright for a moment. */
static inline uint64_t picture_exposure(const PictureLook *l) { return l->exposure < PICTURE_EXPOSURE_MAX ? l->exposure : PICTURE_EXPOSURE_MAX; }
static inline float picture_lift(const PictureLook *l, uint64_t exposure) {
    return exposure >= PICTURE_EXPOSURE_MAX && l->exposure > PICTURE_EXPOSURE_MAX ? (float)l->exposure / (float)PICTURE_EXPOSURE_MAX : 1;
}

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
    uint32_t x = 0;
#ifdef __ARM_NEON
    static const uint8_t upper[16] = { 0, 255, 1, 255, 2, 255, 3, 255, 5, 255, 6, 255, 7, 255, 8, 255 }, lower[16] = { 4, 255, 4, 255, 4, 255, 4, 255, 9, 255, 9, 255, 9, 255, 9, 255 };
    static const int16_t places[8] = { 0, -2, -4, -6, 0, -2, -4, -6 };
    const uint8x16_t up = vld1q_u8(upper), low = vld1q_u8(lower);
    const int16x8_t by = vld1q_s16(places);
    /* 16 bytes are read for ten. */
    for (; x + 16 <= width; x += 8, in += 10, out += 8) {
        uint8x16_t v = vld1q_u8(in);
        vst1q_u16(out, vorrq_u16(vshlq_n_u16(vreinterpretq_u16_u8(vqtbl1q_u8(v, up)), 2), vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(v, low)), by), vdupq_n_u16(3))));
    }
#endif
    for (; x + 4 <= width; x += 4, in += 5, out += 4) {
        out[0] = (uint16_t)(in[0] << 2 | (in[4] & 3));
        out[1] = (uint16_t)(in[1] << 2 | (in[4] >> 2 & 3));
        out[2] = (uint16_t)(in[2] << 2 | (in[4] >> 4 & 3));
        out[3] = (uint16_t)(in[3] << 2 | in[4] >> 6);
    }
}

/* --- the larger sensors --- */
/* A frame as such a sensor gives it. order: the first two colours, 0 red green, 1 green red, 2 green blue; turned: the top is at the bottom. */
typedef struct { const uint8_t *raw; uint32_t width, height, stride, order; bool turned; } PictureLarge;
#define PICTURE_MAX_LARGE 4096u
static inline uint32_t picture_half_line(uint32_t width) { return width / 2 / 4 * 5; }
/* Rows [from, to) of the same picture at half the size, even ones: RAW10 with red first, the right way up, picture_half_line() bytes a line. Each
 * value is the mean of the four nearest of its colour. width is a multiple of 16 or 8 and height of 4. */
static __attribute__((unused)) void picture_halve(const PictureLarge *in, uint8_t *out, uint32_t from, uint32_t to) {
    uint16_t a[PICTURE_MAX_LARGE], b[PICTURE_MAX_LARGE], sum[2][PICTURE_MAX_LARGE];
    const uint32_t width = in->width & ~7u, half = width / 2, line = picture_half_line(width), rx = in->order == 1, ry = in->order == 2;
    if (in->width > PICTURE_MAX_LARGE) return;
    for (uint32_t y = from; y + 2 <= to && 2 * y + 4 <= in->height; y += 2) {
        const uint8_t *rows = in->raw + (size_t)(2 * (in->turned ? in->height / 2 - 2 - y : y)) * in->stride;
        for (uint32_t i = 0; i < 2; i++) {
            const uint8_t *row = rows + (size_t)(i ^ ry) * in->stride;
            uint8_t *to_row = out + (size_t)(y + i) * line;
            picture_unpack(row, a, width), picture_unpack(row + 2 * (size_t)in->stride, b, width);
            for (uint32_t x = 0; x < width; x++) sum[i][x] = (uint16_t)(a[x] + b[x]);
            /* Pairs of values: the first of them stands where red is in its line, or below it. */
            const uint16_t *s = sum[i];
            uint16_t *v = a;
            for (uint32_t x = 0; x < half; x += 2) {
                v[x] = (uint16_t)((s[2 * x + rx] + s[2 * x + rx + 2] + 2) >> 2);
                v[x + 1] = (uint16_t)((s[2 * x + 1 - rx] + s[2 * x + 3 - rx] + 2) >> 2);
            }
            if (in->turned) for (uint32_t x = 0; x < half / 2; x += 2) {
                uint16_t p = v[x], q = v[x + 1];
                v[x] = v[half - 2 - x], v[x + 1] = v[half - 1 - x], v[half - 2 - x] = p, v[half - 1 - x] = q;
            }
            for (uint32_t x = 0; x < half; x += 4, to_row += 5) {
                to_row[0] = (uint8_t)(v[x] >> 2), to_row[1] = (uint8_t)(v[x + 1] >> 2), to_row[2] = (uint8_t)(v[x + 2] >> 2), to_row[3] = (uint8_t)(v[x + 3] >> 2);
                to_row[4] = (uint8_t)((v[x] & 3) | (v[x + 1] & 3) << 2 | (v[x + 2] & 3) << 4 | (v[x + 3] & 3) << 6);
            }
        }
    }
}
/* How many bytes a line takes in memory: the pixels alone, or filled up to 8 or 16. With the right number a row looks like the one two below it;
 * with another one the lowest bits are compared with the rest. 0: this frame does not tell. */
static __attribute__((unused)) uint32_t picture_stride(const uint8_t *raw, uint32_t width, uint32_t height) {
    const uint32_t tight = width / 4 * 5, all[3] = { tight, (tight + 7) & ~7u, (tight + 15) & ~15u };
    uint64_t best = UINT64_MAX, second = UINT64_MAX;
    uint32_t found = 0;
    for (int i = 0; i < 3; i++) {
        if (i && all[i] == all[i - 1]) continue;
        uint64_t unlike = 0;
        for (uint32_t k = 0; k < 64; k++) {
            const uint8_t *a = raw + (size_t)(((2 * k + 1) * (height - 2) / 128) & ~1u) * all[i], *b = a + 2 * (size_t)all[i];
            for (uint32_t x = 0; x < 640; x++) if (x % 5 != 4) unlike += (uint64_t)abs(a[tight / 2 / 5 * 5 + x - 320] - b[tight / 2 / 5 * 5 + x - 320]);
        }
        if (unlike < best) second = best, best = unlike, found = all[i];
        else if (unlike < second) second = unlike;
    }
    return second == UINT64_MAX || (best * 3 < second * 2 && second > 64 * 512) ? found : 0;
}

static inline void picture_line(const uint8_t *raw, uint32_t stride, const uint16_t *calm, uint32_t row, uint16_t *out, uint32_t width) {
    if (!calm) picture_unpack(raw + (size_t)row * stride, out, width);
    else for (uint32_t x = 0; x < width; x++) out[x] = (uint16_t)((calm[(size_t)row * width + x] + 8) >> 4);
}

static inline int picture_clip(int v, int top) { return v < 0 ? 0 : v > top ? top : v; }

/* The grain, for blocks as bright as 16 * i above black, in sixteenths: light itself is grainy (about 4.7 electrons a step without gain), and
 * reading adds a little. Both grow with the gain. by: picture_grain_seen(). */
static inline void picture_grain(uint64_t exposure, float by, uint16_t grain[64]) {
    float gain = (float)exposure / (5214.f * 16.f);
    if (gain < 1) gain = 1;
    for (int i = 0; i < 64; i++) grain[i] = (uint16_t)(16.f * by * sqrtf(.21f * gain * ((float)i * 16.f + 8.f) + .2f * gain * gain + .3f) + 1.f);
}

/* --- how far the whole picture moved --- */
/* The brightness of a frame in cells of 4x4 values, and the same made smaller by two, three times. */
#define PICTURE_LEVELS 4
typedef struct { uint32_t width[PICTURE_LEVELS], height[PICTURE_LEVELS]; uint16_t *cells[PICTURE_LEVELS]; } PictureSmall;
static inline size_t picture_small_values(uint32_t width, uint32_t height) { return (size_t)(width / 4) * (height / 4) * 2; }
static inline void picture_small_at(PictureSmall *s, uint16_t *room, uint32_t width, uint32_t height) {
    for (uint32_t i = 0; i < PICTURE_LEVELS; i++) {
        s->width[i] = width / 4 >> i, s->height[i] = height / 4 >> i, s->cells[i] = room;
        room += (size_t)s->width[i] * s->height[i];
    }
}
/* Rows [from, to) of the first level. The upper eight bits are enough: a cell adds up sixteen values. */
static __attribute__((unused)) void picture_small_rows(const PictureSource *in, PictureSmall *s, uint32_t from, uint32_t to) {
    for (uint32_t y = from; y < to && y < s->height[0]; y++) {
        uint16_t *out = s->cells[0] + (size_t)y * s->width[0];
        memset(out, 0, s->width[0] * sizeof(*out));
        for (uint32_t i = 0; i < 4; i++) {
            const uint8_t *r = in->raw + (size_t)(4 * y + i) * in->stride;
            for (uint32_t x = 0; x < s->width[0]; x++) out[x] = (uint16_t)(out[x] + r[5 * x] + r[5 * x + 1] + r[5 * x + 2] + r[5 * x + 3]);
        }
    }
}
static __attribute__((unused)) void picture_small_rest(PictureSmall *s) {
    for (uint32_t i = 1; i < PICTURE_LEVELS; i++)
        for (uint32_t y = 0; y < s->height[i]; y++) {
            const uint16_t *a = s->cells[i - 1] + (size_t)(2 * y) * s->width[i - 1], *b = a + s->width[i - 1];
            uint16_t *out = s->cells[i] + (size_t)y * s->width[i];
            for (uint32_t x = 0; x < s->width[i]; x++) out[x] = (uint16_t)((a[2 * x] + a[2 * x + 1] + b[2 * x] + b[2 * x + 1] + 2) >> 2);
        }
}
/* The mean difference, in sixteenths, if the picture `then` moved by dx, dy cells to become the one `now`. The same places are compared for
 * every move. scale (256 is 1): how much longer the frame now was exposed. */
static inline int picture_unlike(const PictureSmall *now, const PictureSmall *then, uint32_t level, int dx, int dy, uint32_t scale) {
    int w = (int)now->width[level], h = (int)now->height[level], edge = 2 + (w < h ? w : h) / 5, black = PICTURE_BLACK / 4 * 16;
    uint64_t sum = 0, count = 0;
    for (int y = edge; y < h - edge; y += level ? 1 : 2) {
        const uint16_t *a = now->cells[level] + (size_t)y * (size_t)w, *b = then->cells[level] + (ptrdiff_t)(y - dy) * w - dx;
        uint32_t line = 0;
        for (int x = edge; x < w - edge; x++) {
            int d = a[x] - black - (((b[x] - black) * (int)scale) >> 8);
            line += (uint32_t)(d < 0 ? -d : d);
        }
        sum += line, count += (uint64_t)(w - 2 * edge);
    }
    return count ? (int)(sum * 16 / count) : 0;
}
/* By how many of the sensor's values the picture moved to the right and down since the frame before. Even numbers: red stays on red. From
 * the smallest level, where a cell is 32 values, to the first; no further than 160 values or a fifth of the picture. */
static __attribute__((unused)) void picture_moved(const PictureSmall *now, const PictureSmall *then, uint32_t scale, int moved[2]) {
    int at[2] = { 0, 0 };
    for (uint32_t i = PICTURE_LEVELS; i-- > 0;) {
        int w = (int)now->width[i], h = (int)now->height[i], limit = (w < h ? w : h) / 5, reach = i == PICTURE_LEVELS - 1 ? 5 : 1;
        int x = 2 * at[0], y = 2 * at[1], best = picture_unlike(now, then, i, x, y, scale);
        at[0] = x, at[1] = y;
        for (int dy = -reach; dy <= reach; dy++) for (int dx = -reach; dx <= reach; dx++) {
            if ((!dx && !dy) || abs(x + dx) > limit || abs(y + dy) > limit) continue;
            int u = picture_unlike(now, then, i, x + dx, y + dy, scale);
            if (u < best) best = u, at[0] = x + dx, at[1] = y + dy;
        }
    }
    /* Between two cells: the difference grows evenly to both sides of the right place. */
    int here = picture_unlike(now, then, 0, at[0], at[1], scale);
    for (int k = 0; k < 2; k++) {
        int less = picture_unlike(now, then, 0, at[0] - !k, at[1] - k, scale), more = picture_unlike(now, then, 0, at[0] + !k, at[1] + k, scale), top = less > more ? less : more;
        int values = 4 * at[k] + (top > here ? (less - more) * 2 / (top - here) : 0);
        moved[k] = (values + (values < 0 ? -1 : 1)) / 2 * 2;
    }
}

/* --- grain --- */
/* The frames' running average. calm: width values a line, in sixteenths; grain: for each 8x8 block, how much of a single frame's grain is left
 * in it (255: all, as squares). Read from one, written to the other, for the picture may have moved in between. */
typedef struct { uint16_t *calm; uint8_t *grain; } PictureCalm;
typedef struct {
    uint16_t grain[64];     /* picture_grain() */
    int moved[2];           /* picture_moved() */
    uint32_t scale;         /* 256 is 1: how much longer this frame was exposed than the last */
    bool first;             /* there is nothing to average with */
} PictureStep;
/* blocks: how many could be judged; quiet: how many of them changed less than 0.95 of what the grain does, 30% if `grain` is right; renewed:
 * how many took more than half of the new frame. */
typedef struct { uint32_t blocks, quiet, renewed; } PictureTally;

/* Rows [from, to), multiples of 8. Each block of 8x8 is averaged with where it was in the last picture, as far as the two differ by no more
 * than grain; what moved by itself, or was covered, starts again. */
static __attribute__((unused)) void picture_calm(const PictureSource *in, const PictureCalm *then, const PictureCalm *now, const PictureStep *step, uint32_t from, uint32_t to,
                                                 PictureTally *tally) {
    enum { MOST = PICTURE_MAX_SENSOR / 8 };
    uint16_t line[8][PICTURE_MAX_SENSOR];
    int16_t change[8][PICTURE_MAX_SENSOR];
    float shift[MOST + 2], ratio[MOST + 2], left[MOST + 2];
    uint32_t width = in->width & ~7u, blocks = width / 8;
    int right = step->moved[0], down = step->moved[1], black = PICTURE_BLACK * 16;
    bool still = !right && !down;
    /* While the camera moves the places fit only to a value or so: less of the past, or edges get soft. */
    float least = still ? .125f : .22f;
    if (in->width > PICTURE_MAX_SENSOR || in->width < 16 || (in->width & 7)) return;
    /* The blocks whose place in the last picture is inside it. */
    uint32_t first = right > 0 ? ((uint32_t)right + 7) / 8 : 0, last = right < 0 ? (uint32_t)((int)width + right) / 8 : blocks;
    for (uint32_t y = from; y + 8 <= in->height && y < to; y += 8) {
        uint16_t *out = now->calm + (size_t)y * in->width;
        uint8_t *kept = now->grain + (size_t)(y / 8) * blocks;
        for (uint32_t i = 0; i < 8; i++) {
            picture_unpack(in->raw + (size_t)(y + i) * in->stride, line[i], width);
            for (uint32_t x = 0; x < width; x++) line[i][x] = (uint16_t)(line[i][x] << 4);
        }
        int above = (int)y - down;
        if (step->first || above < 0 || above + 8 > (int)in->height || first >= last) {
            for (uint32_t i = 0; i < 8; i++) memcpy(out + (size_t)i * in->width, line[i], width * sizeof(*out));
            memset(kept, 255, blocks);
            continue;
        }
        for (uint32_t i = 0; i < 8; i++) {
            const uint16_t *old = then->calm + (size_t)(above + (int)i) * in->width - right;
            int scale = (int)step->scale;
            if (scale == 256) for (uint32_t x = 8 * first; x < 8 * last; x++) change[i][x] = (int16_t)(old[x] - line[i][x]);
            else for (uint32_t x = 8 * first; x < 8 * last; x++) {
                int v = black + (((old[x] - black) * scale) >> 8);
                change[i][x] = (int16_t)((v < 0 ? 0 : v > 16368 ? 16368 : v) - line[i][x]);
            }
        }
        const uint8_t *had = then->grain + (size_t)((uint32_t)(above + 4) / 8) * blocks;
        for (uint32_t b = first; b < last; b++) {
            int sum = 0, all = 0, light = 0;
            for (uint32_t i = 0; i < 8; i++) for (uint32_t x = 8 * b; x < 8 * b + 8; x++) {
                int d = change[i][x];
                sum += d, all += d < 0 ? -d : d, light += line[i][x];
            }
            light = (light >> 10) - PICTURE_BLACK;
            /* What was between two blocks has the grain of both. */
            uint32_t place = (uint32_t)((int)(8 * b) - right), p = place / 8, q = p + 1 < blocks && (place & 7) ? p + 1 : p;
            left[b + 1] = (float)(had[p] > had[q] ? had[p] : had[q]) * (1.f / 255);
            /* Grain alone: the mean of 64 values moves by an eighth of it, and their mean change is 0.8 of it. */
            float g = (float)step->grain[light < 0 ? 0 : light > 1008 ? 63 : light >> 4] * sqrtf(1 + left[b + 1]);
            shift[b + 1] = (float)sum * (1.f / 8) / g, ratio[b + 1] = (float)all * (1.f / 64 / .8f) / g;
            if (light < 850) tally->blocks++, tally->quiet += ratio[b + 1] < .95f;
        }
        shift[first] = shift[first + 1], ratio[first] = ratio[first + 1], shift[last + 1] = shift[last], ratio[last + 1] = ratio[last];
        for (uint32_t b = 0; b < blocks; b++) {
            float take = 1, was = 1;
            if (b >= first && b < last) {
                const float *s = shift + b, *r = ratio + b;
                /* With its neighbours a block shows weaker changes than alone. */
                float near = fabsf(s[0] + s[1] + s[2]) * .577f, alone = fabsf(s[1]), a = ((near > alone ? near : alone) - 2.5f) * .4f;
                float c = (r[1] - 1.2f) * 2.5f, d = ((r[0] + r[1] + r[2]) * (1.f / 3) - 1.1f) * 4;
                was = left[b + 1];
                /* The best share of the new frame for what is left in the old ones. */
                take = was / (1 + was);
                if (take < least) take = least;
                a = a > c ? a : c, a = a > d ? a : d;
                if (a > 0) take += (1 - take) * (a > 1 ? 1 : a);
            }
            int old = 256 - (int)(take * 256 + .5f);
            for (uint32_t i = 0; i < 8; i++) {
                const uint16_t *l = line[i] + 8 * b;
                uint16_t *o = out + (size_t)i * in->width + 8 * b;
                if (!old) memcpy(o, l, 8 * sizeof(*o));
                else for (uint32_t k = 0; k < 8; k++) o[k] = (uint16_t)(l[k] + ((change[i][8 * b + k] * old + 128) >> 8));
            }
            was = take * take + (1 - take) * (1 - take) * was;
            kept[b] = (uint8_t)(was * 255 + .99f > 255 ? 255 : was * 255 + .99f);
            tally->renewed += take > .5f;
        }
    }
}
/* How far off picture_grain() is on this sensor, from one frame to the next: 1 is right. Only a picture that stands still can show more grain. */
static __attribute__((unused)) float picture_grain_seen(float by, const PictureTally *t, bool still) {
    if (t->blocks < 1000) return by;
    float quiet = (float)t->quiet / (float)t->blocks;
    if (quiet > .33f) by *= quiet > .6f ? .93f : .98f;
    else if (quiet < .27f && still) by *= quiet < .1f ? 1.05f : 1.015f;
    return by < .4f ? .4f : by > 2 ? 2 : by;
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

/* The source's part from `first`, `span` long, for the target's width; the source has values 0 to `values` - 1, and the outer ones go on beyond. */
static inline void picture_steps(PictureSteps *s, uint32_t width, float first, float span, uint32_t values) {
    const int64_t from = (int64_t)(first * 65536), by = (int64_t)(span * 65536), most = (int64_t)(values - 1) * 256;
    for (uint32_t x = 0; x < width; x++) {
        /* The middle of a target's value in the source's. */
        int64_t p = ((from + (int64_t)(2 * x + 1) * by / (2 * width)) >> 8) - 128;
        p = p < 0 ? 0 : p > most ? most : p;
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
    const float lift = look->lift > 0 ? look->lift : 1;
    const int red = (int)(look->red * lift + .5f), blue = (int)(look->blue * lift + .5f), green = (int)(256 * lift + .5f);
    for (uint32_t x = 0; x < count; x++) {
        uint32_t c = left + x, odd = c & 1, rc = c + odd, gc = c + 1 - odd;
        int r = rl[rc] - PICTURE_BLACK, b = bl[gc] - PICTURE_BLACK, g = ((rl[gc] + bl[rc]) >> 1) - PICTURE_BLACK;
        /* A clipped green with gains on the others would turn highlights pink: white stays white. */
        r = picture_clip((r * red) >> 8, 959), b = picture_clip((b * blue) >> 8, 959), g = picture_clip((g * green) >> 8, 959);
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

/* zoom: 1 is as large a part of the sensor's picture as has the target's shape, more is less of it; right, down: how far its middle is from the
 * picture's, in the sensor's values. Beyond the picture's edge its last values go on. */
typedef struct { float zoom, right, down; } PictureView;
#define PICTURE_ALL (PictureView){ 1, 0, 0 }
/* Rows [from, to) of the target, both even. curve: picture_curve(). The colours are made once for each value of the sensor and then stretched: iOS
 * asks for 12 million pixels, and the sensor gives 2 million. About 160 KiB of stack. */
static __attribute__((unused)) void picture_rows(const PictureSource *in, const PictureLook *look, PictureView view, const uint16_t curve[1024], const PictureTarget *out,
                         uint32_t from, uint32_t to) {
    const uint32_t w = out->width, h = out->height, columns = in->width - 1, rows = in->height - 1;
    if (!w || !h || w > PICTURE_MAX_WIDTH || in->width > PICTURE_MAX_SENSOR || in->width < 8 || in->height < 8 || !(view.zoom > .5f)) return;
    float cw = (float)columns, ch = (float)rows;
    if (cw * (float)h > ch * (float)w) cw = ch * (float)w / (float)h; else ch = cw * (float)h / (float)w;
    cw /= view.zoom, ch /= view.zoom;
    const float first = ((float)columns - cw) / 2 + view.right, top = ((float)rows - ch) / 2 + view.down;
    if (!(cw >= 2 && ch >= 2 && first + cw >= 4 && first <= (float)columns - 4 && fabsf(top) < (float)in->height)) return;
    /* The colour goes by pairs of values: an even start, so that they stay the same pairs while the view moves. */
    const uint32_t left = first <= 0 ? 0 : (uint32_t)first & ~1u, right = first + cw >= (float)columns ? columns : (uint32_t)ceilf(first + cw), count = right - left;
    PictureColors m = picture_colors(out);
    bool ten = out->format == PICTURE_X420 || out->format == PICTURE_XF20;
    PictureSteps wide, half;
    picture_steps(&wide, w, first - (float)left, cw, count), picture_steps(&half, w / 2, (first - (float)left) / 2, cw / 2, (count + 1) / 2);
    const int64_t down = (int64_t)(top * 65536), by = (int64_t)(ch * 65536), most = (int64_t)(rows - 1) * 256;
    PictureLine store[2], *a = &store[0], *b = &store[1];
    a->row = b->row = UINT32_MAX;
    for (uint32_t y = from; y < to && y < h; y++) {
        int64_t p = ((down + (int64_t)(2 * y + 1) * by / (2 * h)) >> 8) - 128;
        p = p < 0 ? 0 : p > most ? most : p;
        uint32_t row = (uint32_t)(p >> 8), next = row + 1 < rows ? row + 1 : row, part = (uint32_t)(p & 255), rest = 256 - part;
        if (a->row != row) {
            if (b->row == row) { PictureLine *t = a; a = b, b = t; }
            else {
                /* So that the first line's colour is smoothed as in the part above this one. */
                bool fresh = a->row == UINT32_MAX && row;
                if (fresh) picture_line_of(in, look, curve, &m, row - 1, left, count, NULL, b, &wide, w, &half);
                picture_line_of(in, look, curve, &m, row, left, count, b->row != UINT32_MAX ? b : NULL, a, &wide, w, &half);
            }
        }
        const PictureLine *second = a;
        if (part && next != row) {
            if (b->row != next) picture_line_of(in, look, curve, &m, next, left, count, a, b, &wide, w, &half);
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

/* --- the same through the camera's picture processor (package/CameraService.h, AppleCameraDraw) --- */
/* Rows [from, to), even ones, as it takes them: 12 bits in 16, red first, without black. The gains are in it already, and white is clipped as above:
 * the processor could not do that before its first matrix. */
static __attribute__((unused)) void picture_feed(const PictureSource *in, const PictureLook *look, uint16_t *out, uint32_t from, uint32_t to) {
    uint16_t line[PICTURE_MAX_SENSOR];
    const float lift = look->lift > 0 ? look->lift : 1;
    const int red = (int)(look->red * lift + .5f), blue = (int)(look->blue * lift + .5f), green = (int)(256 * lift + .5f), black = PICTURE_BLACK * 16, most = 959 * 16;
    if (in->width > PICTURE_MAX_SENSOR) return;
    for (uint32_t y = from; y < to && y < in->height; y++) {
        const uint16_t *v = in->calm ? in->calm + (size_t)y * in->width : line;
        uint16_t *to_row = out + (size_t)y * in->width;
        const int even = y & 1 ? green : red, odd = y & 1 ? blue : green;
        if (!in->calm) {
            picture_unpack(in->raw + (size_t)y * in->stride, line, in->width);
            for (uint32_t x = 0; x < in->width; x++) line[x] = (uint16_t)(line[x] << 4);
        }
        for (uint32_t x = 0; x + 2 <= in->width; x += 2) {
            int a = ((v[x] - black) * even) >> 8, b = ((v[x + 1] - black) * odd) >> 8;
            a = a < 0 ? 0 : a > most ? most : a, b = b < 0 ? 0 : b > most ? most : b;
            to_row[x] = (uint16_t)((a + 2) >> 2), to_row[x + 1] = (uint16_t)((b + 2) >> 2);
        }
    }
}
/* What of the picture picture_rows() shows, in 1/256 of a value. False: the processor cannot do that. It makes pictures an eighth to four times as large,
 * and does not go beyond the edges. */
typedef struct { uint32_t left, top, across, down; } PicturePart;
static __attribute__((unused)) bool picture_part(const PictureSource *in, PictureView view, uint32_t w, uint32_t h, PicturePart *part) {
    const float columns = (float)(in->width - 1), rows = (float)(in->height - 1);
    if (!w || !h || (w | h) & 1 || in->width < 64 || in->height < 48 || !(view.zoom > .5f)) return false;
    float cw = columns, ch = rows;
    if (cw * (float)h > ch * (float)w) cw = ch * (float)w / (float)h; else ch = cw * (float)h / (float)w;
    cw /= view.zoom, ch /= view.zoom;
    if (fabsf(cw - (float)w) < 1) cw = (float)w, ch = (float)h;          /* both ways larger or both smaller, never one of each */
    if (cw * 4 < (float)w || ch * 4 < (float)h || cw > (float)w * 8 || ch > (float)h * 8 || cw < 64 || ch < 48 || cw > columns || ch > rows) return false;
    /* Its values are windows of 2x2, whose middle is half a value further. */
    float left = (columns - cw) / 2 + view.right + .5f, top = (rows - ch) / 2 + view.down + .5f;
    const float right = (float)in->width - cw, bottom = (float)in->height - ch;
    if (!(left > -2 && top > -2 && left < right + 2 && top < bottom + 2)) return false;
    left = left < 0 ? 0 : left > right ? right : left, top = top < 0 ? 0 : top > bottom ? bottom : top;
    *part = (PicturePart){ (uint32_t)(left * 256), (uint32_t)(top * 256), (uint32_t)(cw * 256), (uint32_t)(ch * 256) };
    return true;
}
/* The matrix that pulls the colours apart, with the 273/256 behind it, and the one to brightness and colour, both in 1/1024. */
#define PICTURE_APART { { 1749, -503, -154 }, { -316, 1638, -230 }, { -111, -589, 1792 } }
static __attribute__((unused)) void picture_matrix(const PictureTarget *out, int16_t by[3][3], int16_t add[3]) {
    const PictureColors m = picture_colors(out);
    const int all[3][3] = { { m.yr, m.yg, m.yb }, { m.ur, m.ug, m.ub }, { m.vr, m.vg, m.vb } };
    for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) by[i][k] = (int16_t)((all[i][k] + 2) >> 2);
    by[1][2] = (int16_t)(-by[1][0] - by[1][1]), by[2][0] = (int16_t)(-by[2][1] - by[2][2]);      /* grey stays grey */
    add[0] = (int16_t)m.y0, add[1] = add[2] = 512;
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

static inline float picture_within(float v, float most) { return v < -most ? -most : v > most ? most : v; }
/* Looks at 64x48 places of a frame taken with `exposure` and moves the look towards a middle grey and a neutral average. The driver's
 * frames say what they were exposed with, so the two frames a change takes do not make it swing. *mean: green above black, 0..959. */
static inline void picture_judge(const PictureSource *in, uint64_t exposure, PictureLook *look, uint32_t *mean) {
    uint64_t light = 0, red = 0, green = 0, blue = 0;
    uint32_t places = 0, clipped = 0, coloured = 0;
    const float lift = picture_lift(look, exposure);
    for (uint32_t j = 0; j < 48; j++)
        for (uint32_t i = 0; i < 64; i++) {
            uint32_t x = ((2 * i + 1) * in->width / 128) & ~3u, y = ((2 * j + 1) * in->height / 96) & ~1u;
            const uint8_t *a = in->raw + (size_t)y * in->stride + x / 4 * 5, *b = a + in->stride;
            int r = (a[0] << 2) - PICTURE_BLACK, g = ((a[1] + b[0]) << 1) - PICTURE_BLACK, u = (b[1] << 2) - PICTURE_BLACK;
            r = r < 0 ? 0 : r, g = g < 0 ? 0 : g, u = u < 0 ? 0 : u;
            /* The middle counts twice. */
            uint32_t weight = i >= 16 && i < 48 && j >= 12 && j < 36 ? 2 : 1;
            light += (uint64_t)g * weight, places += weight;
            if ((float)g * lift > 900) clipped += weight;
            if (g > 24 && g < 800 && r < 900 && u < 900) red += (uint64_t)r, green += (uint64_t)g, blue += (uint64_t)u, coloured++;
        }
    uint32_t now = (uint32_t)((float)light * lift / (float)places);
    if (mean) *mean = now;
    if (exposure) {
        /* 150 of 959 is what a picture of ordinary things averages to with 18% grey in the middle of the curve. */
        uint32_t want = clipped * 12 > places ? 95 : 150, ratio = want * 256 / (now ? now : 1);
        if (ratio > 1024) ratio = 1024;
        if (ratio < 64) ratio = 64;
        if (ratio < 236 || ratio > 279) {
            const uint64_t most = look->most > 1 ? (uint64_t)((float)PICTURE_EXPOSURE_MAX * look->most) : PICTURE_EXPOSURE_MAX, next = (lift > 1 ? look->exposure : exposure) * (ratio + 256) / 512;
            look->exposure = next < PICTURE_EXPOSURE_MIN ? PICTURE_EXPOSURE_MIN : next > most ? most : next;
        } else if (!(lift > 1)) look->exposure = exposure;
    }
    if (coloured > 200 && red && blue) {
        const float seen[2] = { logf((float)green / (float)red), logf((float)green / (float)blue) };
        float *gain[2] = { &look->red, &look->blue };
        if (!look->judged) look->held = false, look->by[0] = look->by[1] = 0;
        if (look->judged < 8) look->judged++;
        for (int i = 0; i < 2; i++) {
            if (look->held) look->by[i] = picture_within(logf(*gain[i] / 256) - seen[i], .7f);
            else look->by[i] *= .9955f;
            const float to = fminf(fmaxf(256 * expf(seen[i] + look->by[i]), 256), 1024);
            *gain[i] += (to - *gain[i]) / (float)look->judged;
        }
        look->held = false;
    }
}
#endif
