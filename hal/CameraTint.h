/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The same white and the same brightness from one rear camera to the other. Each sensor sees red and blue in its own way, so each has its own two gains
 * for the same light. What the phone's maker measured (streams.plist, scripts/camera_tuning.py) says what the gains of one become for another; what this
 * phone's cameras are off by beside that is learned at the switches, where both have just looked at the same things. Plain C as CameraPicture.h; package/tests/camera_tint.c. */
#ifndef CAMERA_TINT_H
#define CAMERA_TINT_H
#include <math.h>
#include <stdlib.h>
#include "CameraPicture.h"

/* --- from one to the other --- */
/* How red and how blue white is to a sensor, as parts of green, in the same kinds of light for all sensors. count 0: not known. */
enum { TINT_LIGHTS = 12 };
typedef struct { uint32_t count; float red[TINT_LIGHTS], blue[TINT_LIGHTS]; } TintWhite;
/* Logarithms: what the gains are multiplied by, and the exposure, for the same brightness. */
typedef struct { float red, blue, light; } TintShift;
/* gains: what `from` shows white with (PictureLook). The nearer a light is to the one these belong to, the more it says. */
static inline TintShift tint_between(const TintWhite *from, const TintWhite *to, float red, float blue) {
    TintShift s = { 0, 0, 0 };
    if (!from->count || from->count != to->count || !(red > 0 && blue > 0)) return s;
    const float r = logf(256 / red), b = logf(256 / blue);
    float all = 0;
    for (uint32_t i = 0; i < from->count; i++) {
        const float x = logf(from->red[i]) - r, y = logf(from->blue[i]) - b, far = x * x + y * y + .003f, w = 1 / (far * far);
        all += w, s.red += w * logf(from->red[i] / to->red[i]), s.blue += w * logf(from->blue[i] / to->blue[i]);
    }
    s.red /= all, s.blue /= all;
    return s;
}

/* --- the comparison --- */
/* A small picture of a frame: the mean of 4x4 windows spread over each of its parts, above black. A part that is too dark or clipped has green 0. */
enum { TINT_WIDTH = 32, TINT_HEIGHT = 24 };
typedef struct { float red[TINT_HEIGHT][TINT_WIDTH], green[TINT_HEIGHT][TINT_WIDTH], blue[TINT_HEIGHT][TINT_WIDTH]; } Tint;
static inline void tint_look(const PictureSource *in, Tint *out) {
    for (uint32_t j = 0; j < TINT_HEIGHT; j++) for (uint32_t i = 0; i < TINT_WIDTH; i++) {
        int red = 0, green = 0, blue = 0, most = 0;
        for (uint32_t k = 0; k < 16; k++) {
            const uint32_t x = ((8 * i + 2 * (k & 3) + 1) * in->width / (8 * TINT_WIDTH)) & ~3u, y = ((8 * j + 2 * (k >> 2) + 1) * in->height / (8 * TINT_HEIGHT)) & ~1u;
            const uint8_t *a = in->raw + (size_t)y * in->stride + x / 4 * 5, *b = a + in->stride;
            for (int n = 0; n < 2; n++) most = a[n] > most ? a[n] : b[n] > most ? b[n] : most;
            red += a[0] * 4 + (a[4] & 3) - PICTURE_BLACK, blue += b[1] * 4 + (b[4] >> 2 & 3) - PICTURE_BLACK;
            green += a[1] * 4 + (a[4] >> 2 & 3) + b[0] * 4 + (b[4] & 3) - 2 * PICTURE_BLACK;
        }
        const bool good = most < 235 && green > 32 * 12 && red > 16 * 3 && blue > 16 * 3;
        out->red[j][i] = (float)red / 16, out->green[j][i] = good ? (float)green / 32 : 0, out->blue[j][i] = (float)blue / 16;
    }
}
/* shift: what the near camera's gains are for this light, against the wide one's; light: how much more light it needs, if both frames had the
 * same exposure. like: 1 is the same picture. */
typedef struct { TintShift shift; float like; bool good; } TintMatch;
static inline int tint_order(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
/* near shows about the middle half of what wide does; where exactly is found by the brightness, and it does not matter much for the colours. The middle of the
 * differences counts, so that a thing that moved, or that only one of the two sees, does not. */
static __attribute__((unused)) TintMatch tint_compare(const Tint *wide, const Tint *near) {
    enum { W = TINT_WIDTH / 2, H = TINT_HEIGHT / 2, SIDE = 2, REACH = 3 };
    static const float parts[] = { .46f, .5f, .54f };
    TintMatch best = { .like = -1 };
    float red[H][W], green[H][W], blue[H][W];
    /* A part of this is as large in the scene as one of the wide picture's. */
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        bool all = true;
        red[y][x] = green[y][x] = blue[y][x] = 0;
        for (int k = 0; k < 4; k++) {
            const int i = 2 * x + (k & 1), j = 2 * y + (k >> 1);
            all = all && near->green[j][i] > 0;
            red[y][x] += near->red[j][i], green[y][x] += near->green[j][i], blue[y][x] += near->blue[j][i];
        }
        if (!all) green[y][x] = 0;
    }
    for (unsigned p = 0; p < sizeof parts / sizeof parts[0]; p++) for (int dy = -REACH; dy <= REACH; dy++) for (int dx = -REACH; dx <= REACH; dx++) {
        float rs[H * W], bs[H * W], gs[H * W], a = 0, b = 0, aa = 0, bb = 0, ab = 0;
        int n = 0;
        /* The corners are left out: there each lens has a colour of its own. */
        for (int y = SIDE; y < H - SIDE; y++) for (int x = SIDE; x < W - SIDE; x++) {
            if (!(green[y][x] > 0)) continue;
            const float u = ((float)x + .5f - W / 2) * 2 * parts[p] + TINT_WIDTH / 2 + (float)dx - .5f, v = ((float)y + .5f - H / 2) * 2 * parts[p] + TINT_HEIGHT / 2 + (float)dy - .5f;
            const int i = (int)u, j = (int)v;
            const float c = u - (float)i, d = v - (float)j;
            const float w[4] = { (1 - c) * (1 - d), c * (1 - d), (1 - c) * d, c * d };
            float r = 0, g = 0, l = 0;
            bool all = true;
            for (int k = 0; k < 4; k++) {
                const int at = i + (k & 1), line = j + (k >> 1);
                all = all && wide->green[line][at] > 0;
                r += w[k] * wide->red[line][at], g += w[k] * wide->green[line][at], l += w[k] * wide->blue[line][at];
            }
            if (!all) continue;
            const float one = logf(g), other = logf(green[y][x] / 4);
            a += one, b += other, aa += one * one, bb += other * other, ab += one * other;
            gs[n] = one - other;
            rs[n] = logf(green[y][x] / red[y][x] * r / g), bs[n++] = logf(green[y][x] / blue[y][x] * l / g);
        }
        if (n < 40) continue;
        const float va = aa - a * a / (float)n, vb = bb - b * b / (float)n, like = va > .1f && vb > .1f ? (ab - a * b / (float)n) / sqrtf(va * vb) : -1;
        if (!(like > best.like)) continue;
        qsort(rs, (size_t)n, sizeof(float), tint_order), qsort(bs, (size_t)n, sizeof(float), tint_order), qsort(gs, (size_t)n, sizeof(float), tint_order);
        best.like = like, best.shift = (TintShift){ rs[n / 2], bs[n / 2], gs[n / 2] };
    }
    best.good = best.like > .75f && fabsf(best.shift.red) < .7f && fabsf(best.shift.blue) < .7f;
    return best;
}

/* --- what is learned from it --- */
/* For one camera beside the main one: what its gains are to be multiplied by after tint_between(). */
typedef struct { TintShift rest; uint32_t seen, odd; } TintModel;
#define TINT_MOST .35f
#define TINT_MOST_LIGHT 1.f
/* False: too far from what was learned. Three of these in a row, and it was that that was wrong. */
static inline bool tint_learn(TintModel *m, TintShift rest) {
    if (!(fabsf(rest.red) < TINT_MOST && fabsf(rest.blue) < TINT_MOST)) return false;
    if (m->seen > 2 && (fabsf(rest.red - m->rest.red) > .12f || fabsf(rest.blue - m->rest.blue) > .12f)) {
        if (++m->odd < 3) return false;
        *m = (TintModel){ .seen = 0 };
    }
    m->odd = 0;
    if (m->seen < 1000) m->seen++;
    const float part = 1 / (float)(m->seen < 8 ? m->seen : 8);
    /* A brightness that cannot be, as when the light went on in between, says nothing of the colours. */
    if (fabsf(rest.light) < TINT_MOST_LIGHT) m->rest.light += (rest.light - m->rest.light) * part;
    m->rest.red += (rest.red - m->rest.red) * part, m->rest.blue += (rest.blue - m->rest.blue) * part;
    return true;
}
enum { TINT_VERSION = 2, TINT_KEPT = 4 };
static inline bool tint_again(TintModel *m, const double in[TINT_KEPT]) {
    if (!(in[0] >= 1 && in[0] <= 1000 && fabs(in[1]) < TINT_MOST && fabs(in[2]) < TINT_MOST && fabs(in[3]) < TINT_MOST_LIGHT)) return false;
    *m = (TintModel){ .rest = { (float)in[1], (float)in[2], (float)in[3] }, .seen = (uint32_t)in[0] };
    return true;
}
#endif
