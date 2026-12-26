/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Where the tele camera looks in the main camera's picture, so that one can take the place of the other without a jump. The two are not exactly
 * parallel, the tele camera enlarges by a little more than 2, and the lenses are beside each other: how far apart the pictures are depends on
 * the distance. At each switch the last picture of the one is compared with the first of the other; what comes of it is kept as a place and a slope
 * over the main lens's position, which grows evenly with 1 / distance, as the shift does. Plain C as CameraPicture.h; package/tests/camera_align.c. */
#ifndef CAMERA_ALIGN_H
#define CAMERA_ALIGN_H
#include <math.h>
#include <stdlib.h>
#include "CameraFocus.h"
#include "CameraPicture.h"

/* scale: how many values of the tele camera's picture one of the main one's is; turn: in radians; right, down: from the middle of the main
 * picture to what the tele camera has in its middle, in widths of the main picture. */
typedef struct { float scale, turn, right, down; } AlignPlace;
/* like: 1 is the same picture; rival: the best at quite another place. */
typedef struct { AlignPlace place; float like, rival; bool good; } AlignMatch;
#define ALIGN_LEAST 1.92f
#define ALIGN_MOST 2.28f

/* --- the comparison --- */
/* Each cell against its surroundings, by how bright they are: the cameras differ in brightness, and in how dark the corners are. */
typedef struct { int width, height; float *cells; } AlignPlane;
static inline bool align_plane(AlignPlane *p, const PictureSmall *in, uint32_t level) {
    enum { AROUND = 4 };
    const int w = p->width = (int)in->width[level], h = p->height = (int)in->height[level];
    p->cells = malloc((size_t)w * (size_t)h * sizeof(float));
    uint32_t *sums = calloc((size_t)(w + 1) * (size_t)(h + 1), sizeof(uint32_t));
    if (!p->cells || !sums) { free(sums); return false; }
    for (int y = 0; y < h; y++) {
        const uint16_t *from = in->cells[level] + (size_t)y * (size_t)w;
        uint32_t *to = sums + (size_t)(y + 1) * (size_t)(w + 1) + 1, line = 0;
        for (int x = 0; x < w; x++) line += from[x], to[x] = to[x - (w + 1)] + line;       /* may pass 2^32: the differences are right */
    }
    for (int y = 0; y < h; y++) {
        const int top = y < AROUND ? 0 : y - AROUND, bottom = y + AROUND + 1 > h ? h : y + AROUND + 1;
        const uint32_t *a = sums + (size_t)top * (size_t)(w + 1), *b = sums + (size_t)bottom * (size_t)(w + 1);
        for (int x = 0; x < w; x++) {
            const int left = x < AROUND ? 0 : x - AROUND, right = x + AROUND + 1 > w ? w : x + AROUND + 1;
            const float mean = (float)(b[right] - b[left] - a[right] + a[left]) / (float)((bottom - top) * (right - left)), light = mean - PICTURE_BLACK * 4;
            p->cells[(size_t)y * (size_t)w + (size_t)x] = ((float)in->cells[level][(size_t)y * (size_t)w + (size_t)x] - mean) / (light < 32 ? 32 : light);
        }
    }
    free(sums);
    return true;
}
static inline float align_at(const AlignPlane *p, float x, float y) {      /* 0 <= x < width - 1 */
    const int i = (int)x, k = (int)y;
    const float *c = p->cells + k * p->width + i, u = x - (float)i, v = y - (float)k;
    return (c[0] * (1 - u) + c[1] * u) * (1 - v) + (c[p->width] * (1 - u) + c[p->width + 1] * u) * v;
}
/* What is to be sharp counts four times: things at another distance are at another place. */
static inline float align_weight(const AlignPlane *main, FocusWindow w, int x, int y) {
    const uint32_t a = (uint32_t)(x * 1000 / main->width), b = (uint32_t)(y * 1000 / main->height);
    return a >= w.left && a < w.right && b >= w.top && b < w.bottom ? 4 : 1;
}
/* How alike the two are with the tele picture at that place, -1 to 1. A cell of the tele plane is as large in the scene as one of the main plane's, nearly. */
static inline float align_like(const AlignPlane *main, const AlignPlane *tele, AlignPlace at, FocusWindow window) {
    const float zoom = at.scale / 2, c = cosf(at.turn) * zoom, s = sinf(at.turn) * zoom;
    const float mx = (float)main->width * (.5f + at.right), my = (float)main->height * .5f + (float)main->width * at.down;
    const float rx = (float)tele->width / (2 * zoom), ry = (float)tele->height / (2 * zoom);
    const int left = (int)fmaxf(mx - rx, 0), right = (int)fminf(mx + rx + 1, (float)main->width), top = (int)fmaxf(my - ry, 0), bottom = (int)fminf(my + ry + 1, (float)main->height);
    float n = 0, a = 0, b = 0, aa = 0, bb = 0, ab = 0;
    for (int y = top; y < bottom; y++) {
        float ln = 0, la = 0, lb = 0, laa = 0, lbb = 0, lab = 0;
        for (int x = left; x < right; x++) {
            const float dx = (float)x + .5f - mx, dy = (float)y + .5f - my;
            const float tx = c * dx + s * dy + (float)tele->width / 2 - .5f, ty = c * dy - s * dx + (float)tele->height / 2 - .5f;
            if (!(tx >= 0 && ty >= 0 && tx < (float)(tele->width - 1) && ty < (float)(tele->height - 1))) continue;
            const float w = align_weight(main, window, x, y), t = align_at(tele, tx, ty), m = main->cells[y * main->width + x];
            ln += w, la += w * m, lb += w * t, laa += w * m * m, lbb += w * t * t, lab += w * m * t;
        }
        n += ln, a += la, b += lb, aa += laa, bb += lbb, ab += lab;
    }
    if (n < 64) return -1;
    const float va = aa - a * a / n, vb = bb - b * b / n;
    return va > 0 && vb > 0 ? (ab - a * b / n) / sqrtf(va * vb) : -1;
}
/* All places, on the smallest pictures: a cell is 16 values of the main one. */
enum { ALIGN_REACH = 14 };
static inline void align_search(const AlignPlane *main, const AlignPlane *tele, FocusWindow window, AlignMatch *best) {
    enum { SIDE = 2 * ALIGN_REACH + 1 };
    static const float steps[] = { 1.94f, 1.98f, 2.02f, 2.06f, 2.1f, 2.14f, 2.18f, 2.22f, 2.26f };
    float top[SIDE][SIDE];
    int at[2] = { 0, 0 };
    float *warped = malloc((size_t)(main->width * main->height) * 2 * sizeof(float)), *weights = warped + main->width * main->height;
    best->like = best->rival = -1;
    if (!warped) return;
    for (int i = 0; i < SIDE; i++) for (int k = 0; k < SIDE; k++) top[i][k] = -1;
    for (size_t n = 0; n < sizeof steps / sizeof steps[0]; n++) {
        const float zoom = steps[n] / 2;
        const int w = (int)((float)tele->width / zoom) - 2, h = (int)((float)tele->height / zoom) - 2, left = (main->width - w) / 2, up = (main->height - h) / 2;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
            const float tx = ((float)(left + x) + .5f - (float)main->width / 2) * zoom + (float)tele->width / 2 - .5f, ty = ((float)(up + y) + .5f - (float)main->height / 2) * zoom + (float)tele->height / 2 - .5f;
            warped[y * w + x] = align_at(tele, fminf(fmaxf(tx, 0), (float)tele->width - 1.01f), fminf(fmaxf(ty, 0), (float)tele->height - 1.01f));
        }
        for (int dy = -ALIGN_REACH; dy <= ALIGN_REACH; dy++) for (int dx = -ALIGN_REACH; dx <= ALIGN_REACH; dx++) {
            if (left + dx < 0 || up + dy < 0 || left + dx + w > main->width || up + dy + h > main->height) continue;
            float c = 0, a = 0, b = 0, aa = 0, bb = 0, ab = 0;
            for (int y = 0; y < h; y++) {
                const float *m = main->cells + (up + dy + y) * main->width + left + dx, *t = warped + y * w;
                for (int x = 0; x < w; x++) weights[x] = align_weight(main, window, left + dx + x, up + dy + y);
                for (int x = 0; x < w; x++) { const float g = weights[x], gm = g * m[x], gt = g * t[x]; c += g, a += gm, b += gt, aa += gm * m[x], bb += gt * t[x], ab += gm * t[x]; }
            }
            const float va = aa - a * a / c, vb = bb - b * b / c, like = va > 0 && vb > 0 ? (ab - a * b / c) / sqrtf(va * vb) : -1;
            float *was = &top[dy + ALIGN_REACH][dx + ALIGN_REACH];
            if (like > *was) *was = like;
            if (like > best->like) best->like = like, at[0] = dx, at[1] = dy, best->place = (AlignPlace){ steps[n], 0, (float)dx / (float)main->width, (float)dy / (float)main->width };
        }
    }
    free(warped);
    for (int dy = -ALIGN_REACH; dy <= ALIGN_REACH; dy++) for (int dx = -ALIGN_REACH; dx <= ALIGN_REACH; dx++)
        if ((abs(dx - at[0]) > 3 || abs(dy - at[1]) > 3) && top[dy + ALIGN_REACH][dx + ALIGN_REACH] > best->rival) best->rival = top[dy + ALIGN_REACH][dx + ALIGN_REACH];
}
/* From there uphill, a step of a cell and less: along both sides, larger and smaller, turned both ways. */
static inline void align_climb(const AlignPlane *main, const AlignPlane *tele, FocusWindow window, AlignMatch *best) {
    const float cell = 1 / (float)main->width;
    best->like = align_like(main, tele, best->place, window);
    for (float step = 1; step > .1f; step /= 2) for (int again = 0, better = 1; better && again < 6; again++) {
        better = 0;
        for (int i = 0; i < 8; i++) {
            AlignPlace p = best->place;
            const float by = i & 1 ? -step : step;
            if (i < 2) p.right += by * cell; else if (i < 4) p.down += by * cell; else if (i < 6) p.scale += by * cell * 8; else p.turn += by * cell * 4;
            const float like = align_like(main, tele, p, window);
            if (like > best->like) best->like = like, best->place = p, better = 1;
        }
    }
}
/* window: the part of the main picture that is to be sharp. Some 30 ms. */
static __attribute__((unused)) AlignMatch align_match(const PictureSmall *main, const PictureSmall *tele, FocusWindow window) {
    AlignMatch m = { .like = -1, .rival = -1 };
    AlignPlane a[3] = { { 0 } }, b[3] = { { 0 } };
    bool ok = true;
    for (uint32_t i = 0; i < 3; i++) ok = align_plane(&a[i], main, i) && align_plane(&b[i], tele, i + 1) && ok;
    if (ok) {
        align_search(&a[2], &b[2], window, &m);
        const float first = m.like;
        m.good = first > .4f && first > m.rival + .1f;
        if (m.good) {
            align_climb(&a[1], &b[1], window, &m);
            /* In the dark the finest pictures are nothing but grain. */
            AlignMatch fine = m;
            align_climb(&a[0], &b[0], window, &fine);
            if (fine.like > .25f) m.like = fine.like, m.place = fine.place;
            m.good = m.like > .15f && m.place.scale > ALIGN_LEAST && m.place.scale < ALIGN_MOST && fabsf(m.place.turn) < .06f;
        }
    }
    for (int i = 0; i < 3; i++) free(a[i].cells), free(b[i].cells);
    return m;
}

/* --- what is learned from it --- */
/* For right and down: the place with the lens at ALIGN_FAR, and what ALIGN_WAY more of the lens's way adds. sure: how unsure both are, a
 * covariance. The first switch gives the place; the slope comes with things at different distances. */
enum { ALIGN_FAR = 400, ALIGN_WAY = 350, ALIGN_VERSION = 1 };
typedef struct { float at[2], slope[2], unsure[3], scale, turn; uint32_t seen, odd; } AlignModel;
#define ALIGN_NEW (AlignModel){ .unsure = { .04f * .04f, 0, .05f * .05f }, .scale = 2 }
static inline float align_way(uint32_t lens) { return ((float)lens - ALIGN_FAR) / ALIGN_WAY; }
static inline AlignPlace align_expect(const AlignModel *m, uint32_t lens) {
    const float u = align_way(lens);
    return (AlignPlace){ m->scale, m->turn, m->at[0] + u * m->slope[0], m->at[1] + u * m->slope[1] };
}
/* False: too far from what was expected. Three of these in a row, and it was the expectation that was wrong. */
static inline bool align_learn(AlignModel *m, AlignPlace p, uint32_t lens) {
    const float u = align_way(lens), noise = .005f * .005f, drift = .0007f * .0007f;
    const AlignPlace e = align_expect(m, lens);
    const float off[2] = { p.right - e.right, p.down - e.down };
    float *q = m->unsure;
    q[0] += drift, q[2] += drift;
    float g0 = q[0] + u * q[1], g1 = q[1] + u * q[2], all = g0 + u * g1 + noise;
    if (m->seen && (off[0] * off[0] + off[1] * off[1] > 16 * all || fabsf(p.scale - m->scale) > .06f)) {
        if (++m->odd < 3) return false;
        *m = ALIGN_NEW;
        return align_learn(m, p, lens);
    }
    g0 /= all, g1 /= all;
    for (int i = 0; i < 2; i++) m->at[i] += g0 * off[i], m->slope[i] += g1 * off[i];
    const float a = q[0] + u * q[1], b = q[1] + u * q[2];
    q[0] -= g0 * a, q[2] -= g1 * b, q[1] -= g0 * b;
    m->odd = 0;
    if (m->seen < 1000) m->seen++;
    const float part = 1 / (float)(m->seen < 8 ? m->seen : 8);
    m->scale += (p.scale - m->scale) * part, m->turn += (p.turn - m->turn) * part;
    return true;
}
/* The numbers to keep, and back; false: they make no sense. */
enum { ALIGN_KEPT = 11 };
static inline void align_kept(const AlignModel *m, double out[ALIGN_KEPT]) {
    const double all[ALIGN_KEPT] = { ALIGN_VERSION, m->seen, m->scale, m->turn, m->at[0], m->at[1], m->slope[0], m->slope[1], m->unsure[0], m->unsure[1], m->unsure[2] };
    for (int i = 0; i < ALIGN_KEPT; i++) out[i] = all[i];
}
static inline bool align_again(AlignModel *m, const double in[ALIGN_KEPT]) {
    for (int i = 0; i < ALIGN_KEPT; i++) if (!isfinite(in[i])) return false;
    if (in[0] != ALIGN_VERSION || in[1] < 1 || in[1] > 1000 || in[2] < ALIGN_LEAST || in[2] > ALIGN_MOST || fabs(in[3]) > .06) return false;
    for (int i = 4; i < 8; i++) if (fabs(in[i]) > .2) return false;
    if (in[8] <= 0 || in[8] > .01 || in[10] <= 0 || in[10] > .01 || in[9] * in[9] >= in[8] * in[10]) return false;
    *m = (AlignModel){ { (float)in[4], (float)in[5] }, { (float)in[6], (float)in[7] }, { (float)in[8], (float)in[9], (float)in[10] }, (float)in[2], (float)in[3], (uint32_t)in[1], 0 };
    return true;
}

/* --- what is done with it --- */
/* iOS takes the middle of the main picture for its zoom. Up to ALIGN_FROM it gets the picture as it is, at ALIGN_TO the one of which the middle half is
 * what the tele camera shows (it takes over at 1.95 and gives back at 1.9); between them the one goes over into the other. There is enough around the middle by then. The turn stays. */
#define ALIGN_FROM 1.3f
#define ALIGN_TO 1.85f
static inline PictureView align_view(AlignPlace p, float zoom, uint32_t width, uint32_t tele) {
    float part = (zoom - ALIGN_FROM) / (ALIGN_TO - ALIGN_FROM);
    part = part < 0 ? 0 : part > 1 ? 1 : part;
    part = part * part * (3 - 2 * part);
    const float larger = p.scale / 2 * (float)(width - 1) / (float)(tele - 1);
    return (PictureView){ 1 + (larger - 1) * part, p.right * (float)width * part, p.down * (float)width * part };
}
#endif
