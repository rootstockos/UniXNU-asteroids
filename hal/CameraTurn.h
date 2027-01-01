/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A part of an 8 bit picture (420f/420v: Y, then CbCr pairs), made smaller, turned by quarters and mirrored, in one pass on the processor: what Apple's
 * scaler does for the preview. Every pixel is the mean of the part of the source it covers. */
#ifndef CAMERA_TURN_H
#define CAMERA_TURN_H
#include <arm_neon.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t *data; size_t stride; int width, height, bytes; } TurnPlane;      /* width in pixels of `bytes` bytes, 1 or 2 */
typedef struct { double x, y, width, height; } TurnRect;                                   /* in pixels of the plane */
typedef struct { int32_t from; uint8_t weight[4]; } TurnTap;                               /* four neighbours, 128 in all */
enum { TurnMost = 4096 };
typedef struct {
    TurnPlane from, to;
    int quarters, wide, high;       /* the picture as it comes out before it is turned */
    int first, bytes;               /* the bytes of a source row that are needed */
    TurnTap *across, *down;
} Turn;

static inline bool turn_taps(TurnTap *taps, int count, double start, double length, int limit, bool reverse) {
    const double step = length / count, width = step > 1 ? step : 1;
    if (!(step > 0) || step > 3 || limit < 4) return false;
    for (int i = 0; i < count; i++) {
        const int k = reverse ? count - 1 - i : i;
        const double middle = start + (k + .5) * step, a = middle - width / 2, b = middle + width / 2;
        const int first = (int)floor(a), base = first < 0 ? 0 : first > limit - 4 ? limit - 4 : first;
        double part[4] = { 0, 0, 0, 0 };
        for (int j = first; j < b; j++) {
            const double low = j > a ? j : a, high = j + 1 < b ? j + 1 : b;
            int at = (j < 0 ? 0 : j >= limit ? limit - 1 : j) - base;
            if (at > 3) at = 3;
            if (high > low) part[at] += (high - low) / width;
        }
        int sum = 0, most = 0, whole[4];
        for (int j = 0; j < 4; j++) {
            sum += whole[j] = (int)lrint(part[j] * 128);
            if (whole[j] > whole[most]) most = j;
        }
        whole[most] += 128 - sum;
        taps[i].from = base;
        for (int j = 0; j < 4; j++) taps[i].weight[j] = (uint8_t)whole[j];
    }
    return true;
}

/* false: not for this (more than three times smaller, or no memory). `quarters` clockwise, then mirrored from left to right. */
static inline bool turn_prepare(Turn *t, TurnPlane from, TurnRect part, TurnPlane to, int quarters, bool mirror) {
    quarters &= 3;
    const bool side = quarters & 1;
    *t = (Turn){ .from = from, .to = to, .quarters = quarters, .wide = side ? to.height : to.width, .high = side ? to.width : to.height };
    if (from.bytes != to.bytes || (from.bytes != 1 && from.bytes != 2) || t->wide < 8 || t->high < 8 || t->wide > TurnMost || t->high > TurnMost || from.width > 2 * TurnMost) return false;
    if (part.x < 0 || part.y < 0 || part.x + part.width > from.width + 1e-6 || part.y + part.height > from.height + 1e-6) return false;
    TurnTap *taps = malloc(sizeof(TurnTap) * (size_t)(t->wide + t->high));
    if (!taps) return false;
    t->across = taps, t->down = taps + t->wide;
    /* Clockwise once: the last row becomes the first column. Mirrored is what comes out. */
    const bool back = (quarters == 2 || quarters == 3) != (mirror && !side), up = (quarters == 1 || quarters == 2) != (mirror && side);
    if (!turn_taps(t->across, t->wide, part.x, part.width, from.width, back) || !turn_taps(t->down, t->high, part.y, part.height, from.height, up)) {
        free(taps), t->across = t->down = NULL;
        return false;
    }
    const int one = t->across[0].from, two = t->across[t->wide - 1].from;
    t->first = (one < two ? one : two) * from.bytes;
    t->bytes = ((one > two ? one : two) + 4) * from.bytes - t->first;
    return true;
}
static inline void turn_done(Turn *t) { free(t->across), t->across = t->down = NULL; }

/* One row out of four. `out` has room for 16 bytes more than are asked for. */
static inline void turn_down(const Turn *t, const TurnTap *tap, uint8_t *out) {
    const uint8_t *r = t->from.data + (size_t)tap->from * t->from.stride + t->first, *s[4] = { r, r + t->from.stride, r + 2 * t->from.stride, r + 3 * t->from.stride };
    const uint8x16_t w0 = vdupq_n_u8(tap->weight[0]), w1 = vdupq_n_u8(tap->weight[1]), w2 = vdupq_n_u8(tap->weight[2]), w3 = vdupq_n_u8(tap->weight[3]);
    int x = 0;
    for (; x + 16 <= t->bytes; x += 16) {
        const uint8x16_t a = vld1q_u8(s[0] + x), b = vld1q_u8(s[1] + x), c = vld1q_u8(s[2] + x), d = vld1q_u8(s[3] + x);
        const uint16x8_t low = vmlal_u8(vmlal_u8(vmlal_u8(vmull_u8(vget_low_u8(a), vget_low_u8(w0)), vget_low_u8(b), vget_low_u8(w1)), vget_low_u8(c), vget_low_u8(w2)), vget_low_u8(d), vget_low_u8(w3));
        const uint16x8_t high = vmlal_high_u8(vmlal_high_u8(vmlal_high_u8(vmull_high_u8(a, w0), b, w1), c, w2), d, w3);
        vst1q_u8(out + x, vrshrn_high_n_u16(vrshrn_n_u16(low, 7), high, 7));
    }
    for (; x < t->bytes; x++) out[x] = (uint8_t)((s[0][x] * tap->weight[0] + s[1][x] * tap->weight[1] + s[2][x] * tap->weight[2] + s[3][x] * tap->weight[3] + 64) >> 7);
}
static inline uint32_t turn_load(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
__attribute__((target("dotprod"))) static inline void turn_across(const Turn *t, const uint8_t *row, uint8_t *out) {
    const TurnTap *tap = t->across;
    row -= t->first;
    int x = 0;
    if (t->from.bytes == 1) {
        for (; x + 8 <= t->wide; x += 8, tap += 8) {
            uint32x4_t p = vdupq_n_u32(turn_load(row + tap[0].from)), q = vdupq_n_u32(turn_load(row + tap[4].from));
            p = vld1q_lane_u32((const void *)(row + tap[1].from), p, 1), p = vld1q_lane_u32((const void *)(row + tap[2].from), p, 2), p = vld1q_lane_u32((const void *)(row + tap[3].from), p, 3);
            q = vld1q_lane_u32((const void *)(row + tap[5].from), q, 1), q = vld1q_lane_u32((const void *)(row + tap[6].from), q, 2), q = vld1q_lane_u32((const void *)(row + tap[7].from), q, 3);
            const uint32x4_t v = vld2q_u32((const void *)tap).val[1], w = vld2q_u32((const void *)(tap + 4)).val[1];
            const uint32x4_t a = vdotq_u32(vdupq_n_u32(64), vreinterpretq_u8_u32(p), vreinterpretq_u8_u32(v)), b = vdotq_u32(vdupq_n_u32(64), vreinterpretq_u8_u32(q), vreinterpretq_u8_u32(w));
            vst1_u8(out + x, vshrn_n_u16(vcombine_u16(vmovn_u32(a), vmovn_u32(b)), 7));
        }
        for (; x < t->wide; x++, tap++) {
            const uint8_t *p = row + tap->from;
            out[x] = (uint8_t)((p[0] * tap->weight[0] + p[1] * tap->weight[1] + p[2] * tap->weight[2] + p[3] * tap->weight[3] + 64) >> 7);
        }
        return;
    }
    static const uint8_t order[16] = { 0, 2, 4, 6, 1, 3, 5, 7, 8, 10, 12, 14, 9, 11, 13, 15 };
    const uint8x16_t apart = vld1q_u8(order);
    for (; x + 4 <= t->wide; x += 4, tap += 4) {
        const uint8x16_t p = vqtbl1q_u8(vcombine_u8(vld1_u8(row + 2 * tap[0].from), vld1_u8(row + 2 * tap[1].from)), apart), q = vqtbl1q_u8(vcombine_u8(vld1_u8(row + 2 * tap[2].from), vld1_u8(row + 2 * tap[3].from)), apart);
        const uint32x4_t w = vld2q_u32((const void *)tap).val[1];
        const uint32x4_t a = vdotq_u32(vdupq_n_u32(64), p, vreinterpretq_u8_u32(vzip1q_u32(w, w))), b = vdotq_u32(vdupq_n_u32(64), q, vreinterpretq_u8_u32(vzip2q_u32(w, w)));
        vst1_u8(out + 2 * x, vshrn_n_u16(vcombine_u16(vmovn_u32(a), vmovn_u32(b)), 7));
    }
    for (; x < t->wide; x++, tap++) for (int c = 0; c < 2; c++) {
        const uint8_t *p = row + 2 * tap->from + c;
        out[2 * x + c] = (uint8_t)((p[0] * tap->weight[0] + p[2] * tap->weight[1] + p[4] * tap->weight[2] + p[6] * tap->weight[3] + 64) >> 7);
    }
}
/* Eight rows into eight columns from `column` on. */
static inline void turn_side(const Turn *t, const uint8_t *rows, size_t stride, int column) {
    uint8_t *to = t->to.data + (size_t)column * (size_t)t->to.bytes;
    int x = 0;
    if (t->to.bytes == 1) {
        for (; x + 8 <= t->wide; x += 8, to += 8 * t->to.stride) {
            uint8x8_t r[8];
            for (int i = 0; i < 8; i++) r[i] = vld1_u8(rows + (size_t)i * stride + x);
            const uint8x8x2_t a = vtrn_u8(r[0], r[1]), b = vtrn_u8(r[2], r[3]), c = vtrn_u8(r[4], r[5]), d = vtrn_u8(r[6], r[7]);
            uint32x2x2_t v[4];
            for (int i = 0; i < 2; i++) {
                const uint16x4x2_t e = vtrn_u16(vreinterpret_u16_u8(a.val[i]), vreinterpret_u16_u8(b.val[i])), f = vtrn_u16(vreinterpret_u16_u8(c.val[i]), vreinterpret_u16_u8(d.val[i]));
                v[i] = vtrn_u32(vreinterpret_u32_u16(e.val[0]), vreinterpret_u32_u16(f.val[0])), v[i + 2] = vtrn_u32(vreinterpret_u32_u16(e.val[1]), vreinterpret_u32_u16(f.val[1]));
            }
            for (int i = 0; i < 8; i++) vst1_u8(to + (size_t)i * t->to.stride, vreinterpret_u8_u32(v[i & 3].val[i >> 2]));
        }
        for (; x < t->wide; x++, to += t->to.stride) for (int i = 0; i < 8; i++) to[i] = rows[(size_t)i * stride + (size_t)x];
        return;
    }
    for (; x + 8 <= t->wide; x += 8, to += 8 * t->to.stride) {
        uint16x8_t r[8];
        for (int i = 0; i < 8; i++) r[i] = vreinterpretq_u16_u8(vld1q_u8(rows + (size_t)i * stride + 2 * x));
        const uint16x8x2_t a = vtrnq_u16(r[0], r[1]), b = vtrnq_u16(r[2], r[3]), c = vtrnq_u16(r[4], r[5]), d = vtrnq_u16(r[6], r[7]);
        for (int i = 0; i < 2; i++) {
            const uint32x4x2_t e = vtrnq_u32(vreinterpretq_u32_u16(a.val[i]), vreinterpretq_u32_u16(b.val[i])), f = vtrnq_u32(vreinterpretq_u32_u16(c.val[i]), vreinterpretq_u32_u16(d.val[i]));
            for (int j = 0; j < 2; j++) {
                const uint64x2_t g = vreinterpretq_u64_u32(e.val[j]), h = vreinterpretq_u64_u32(f.val[j]);
                vst1q_u8(to + (size_t)(i + 2 * j) * t->to.stride, vreinterpretq_u8_u64(vtrn1q_u64(g, h)));
                vst1q_u8(to + (size_t)(i + 2 * j + 4) * t->to.stride, vreinterpretq_u8_u64(vtrn2q_u64(g, h)));
            }
        }
    }
    for (; x < t->wide; x++, to += t->to.stride) for (int i = 0; i < 8; i++) memcpy(to + 2 * i, rows + (size_t)i * stride + 2 * x, 2);
}

/* The rows from `from` to `to` of `high`, which others may do at the same time; from: a multiple of 8. */
static inline bool turn_part(const Turn *t, int from, int to) {
    uint8_t *room = malloc((size_t)t->bytes + 16 + 8 * (2 * TurnMost + 16));
    if (!room) return false;
    uint8_t *side = room + t->bytes + 16;
    const size_t stride = 2 * TurnMost + 16;
    if (!(t->quarters & 1)) for (int y = from; y < to; y++) turn_down(t, &t->down[y], room), turn_across(t, room, t->to.data + (size_t)y * t->to.stride);
    else for (int y = from; y < to; y += 8) {
        const int start = y + 8 <= t->high ? y : t->high - 8;      /* the last columns once more: always eight */
        for (int i = 0; i < 8; i++) turn_down(t, &t->down[start + i], room), turn_across(t, room, side + (size_t)i * stride);
        turn_side(t, side, stride, start);
    }
    free(room);
    return true;
}
#endif
