/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Autofocus by contrast: how sharp a part of a frame is, and the search for the lens position where it is sharpest. The sensors also have pixels
 * that tell the direction and distance (phase), which nothing here reads yet. Plain C as CameraPicture.h; package/tests/camera_focus.c has a lens. */
#ifndef CAMERA_FOCUS_H
#define CAMERA_FOCUS_H
#include "CameraPicture.h"

/* Of the picture's width and height, in thousandths. */
typedef struct { uint32_t left, top, right, bottom; } FocusWindow;
#define FOCUS_MIDDLE (FocusWindow){ 300, 300, 700, 700 }

/* Contrast between neighbours by the brightness there, twice: of blocks of eight pixels, which still differ far from the right place, and of
 * two pixels, which find it exactly. Each is the product of what the two greens of every four pixels say of the same step: what is there shows in
 * both, the grain only in one, so it does not count, however dark it is. doubt, unsure: how far off coarse and fine still may be by the grain. grain, dust: what the greens differ by there. light: the mean above black. */
typedef struct { float coarse, fine, light, doubt, unsure, grain, dust; } FocusSharp;
static inline uint32_t focus_least(uint32_t a, uint32_t b) { return a < b ? a : b; }
static __attribute__((unused)) FocusSharp focus_sharp(const PictureSource *in, FocusWindow w) {
    enum { MOST = PICTURE_MAX_SENSOR / 2, BLOCK = 4 };
    uint16_t line[2][PICTURE_MAX_SENSOR + 8];
    uint16_t cells[2][2][MOST];             /* the greens, two rows of each */
    uint32_t blocks[2][2][MOST / BLOCK] = { { { 0 } } };
    uint32_t left = focus_least(w.left, 900) * in->width / 1000 & ~7u, right = focus_least(w.right, 1000) * in->width / 1000 & ~7u;
    uint32_t top = focus_least(w.top, 900) * in->height / 1000 & ~7u, bottom = focus_least(w.bottom, 1000) * in->height / 1000 & ~7u;
    FocusSharp s = { 0, 0, 0, 0, 0, 0, 0 };
    if (in->width > PICTURE_MAX_SENSOR) return s;
    if (right < left + 64) right = left + 64 < in->width ? left + 64 : in->width & ~7u, left = right - 64;
    if (bottom < top + 64) bottom = top + 64 < in->height ? top + 64 : in->height & ~7u, top = bottom - 64;
    const uint32_t count = (right - left) / 2, wide = count / BLOCK, rows = (bottom - top) / 2;
    int64_t fine = 0, coarse = 0;
    uint64_t light = 0, fines = 0, coarses = 0, all = 0, apart = 0;
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *at = in->raw + (size_t)(top + 2 * y) * in->stride + left / 4 * 5;
        /* picture_unpack() reads up to six bytes past the last pixels it is asked for: within the frame, but for its very end. */
        for (int i = 0; i < 2; i++) picture_unpack(at + i * in->stride, line[i], 2 * count);
        uint16_t *restrict a = cells[y & 1][0], *restrict b = cells[y & 1][1];
        const uint16_t *restrict a0 = cells[~y & 1][0], *restrict b0 = cells[~y & 1][1];
        for (uint32_t x = 0; x < count; x++) a[x] = line[0][2 * x + 1], b[x] = line[1][2 * x];
        int32_t sum = 0;                    /* 2048 products of two steps of one pixel just fit */
        for (uint32_t x = 0; x + 1 < count; x++) sum += (a[x + 1] - a[x]) * (b[x + 1] - b[x]);
        fine += sum, fines += count - 1, sum = 0;
        for (uint32_t x = 0; x + 1 < count; x++) { const int32_t d = a[x + 1] - a[x] - b[x + 1] + b[x]; sum += d * d >> 2; }
        apart += (uint32_t)sum, sum = 0;
        if (y) { for (uint32_t x = 0; x < count; x++) sum += (a[x] - a0[x]) * (b[x] - b0[x]); fine += sum, fines += count; }
        uint32_t *restrict c = blocks[y / BLOCK & 1][0], *restrict d = blocks[y / BLOCK & 1][1];
        const uint32_t *restrict c0 = blocks[~(y / BLOCK) & 1][0], *restrict d0 = blocks[~(y / BLOCK) & 1][1];
        if (y % BLOCK == 0) memset(blocks[y / BLOCK & 1], 0, sizeof blocks[0]);
        for (uint32_t x = 0; x < wide * BLOCK; x++) c[x / BLOCK] += a[x], d[x / BLOCK] += b[x];
        if (y % BLOCK != BLOCK - 1) continue;
        for (uint32_t x = 0; x < wide; x++) light += c[x] + d[x];
        for (int way = 0; way < (y >= BLOCK ? 2 : 1); way++) {
            const uint32_t n = way ? wide : wide - 1;
            for (uint32_t x = 0; x < n; x++) {
                const int64_t one = way ? (int64_t)c[x] - c0[x] : (int64_t)c[x + 1] - c[x], two = way ? (int64_t)d[x] - d0[x] : (int64_t)d[x + 1] - d[x];
                coarse += one * two, all += (uint64_t)((one - two) * (one - two));
            }
            coarses += n;
        }
    }
    s.light = (float)light / (float)(wide * BLOCK * rows) / 2 - PICTURE_BLACK;
    const float by = s.light < 2 ? 2 : s.light, one = 1e6f / (by * by), block = one / (BLOCK * BLOCK * BLOCK * BLOCK);
    s.fine = (float)fine / (float)fines * one;
    s.coarse = (float)coarse / (float)coarses * block;
    /* The greens differ by the grain of both: half of that is the grain of one, and a sum of n products of two of them strays by it, times the root of n. */
    s.grain = (float)all / 4 / (float)coarses * block, s.dust = (float)apart / (float)(rows * (count - 1)) * one;
    s.doubt = 2 * s.grain / sqrtf((float)coarses), s.unsure = 2 * s.dust / sqrtf((float)fines);
    return s;
}

/* The search: along the whole way or around where the lens is, in wide steps, then in narrow ones around the best, and to the top of the curve
 * through the best three. While it looks for nothing it watches: when what it sees stays another for a while and is still, it searches anew.
 * Positions are the lens driver's; the ends are left out. On the phone a room was sharp at 395 (main) and 515 (tele), and what is near at 750. */
enum { FOCUS_DIM = 200 /* so much doubt asks for more frames */, FOCUS_LOOKS = 3, FOCUS_LOW = 208, FOCUS_HIGH = 960, FOCUS_REST = 512, FOCUS_WIDE = 48, FOCUS_NARROW = 12, FOCUS_AROUND = 144, FOCUS_MOST = 40, FOCUS_PATIENCE = 6 };
typedef enum { FocusWatches, FocusWide, FocusNarrow, FocusGoes } FocusStep;
typedef struct {
    FocusStep step;
    bool whole, found, held;            /* found: the last search had a result; held: no search but when asked */
    bool sure;                          /* the lens is where the last search found something, and no other one has begun */
    bool close;                         /* the last search was left when only the narrow steps were missing */
    uint32_t want, from, next, last, count, frames, odd, still;
    uint32_t at[FOCUS_MOST];
    float sharp[FOCUS_MOST];
    float plain[FOCUS_MOST], grain[FOCUS_MOST], dimmest, brightest;     /* what sharp[] is made of, and the light meanwhile */
    FocusSharp kept, before;            /* where the last search ended; the frame before */
    float top;                          /* the best of the narrow steps */
    float doubt;                        /* the most the grain may have added to one of sharp[] */
    FocusSharp sum;                     /* of the frames seen at this place, when there is much grain */
    uint32_t looks;
    uint32_t about;                     /* what the wide steps found */
    uint32_t searches, again;
    uint32_t quiet, pause;              /* looks since the last search; how many it takes for the next one */
} Focus;
enum { FOCUS_PAUSE = 8, FOCUS_PAUSE_MOST = 48, FOCUS_CLEAR = 6 };       /* CLEAR: this many times the doubt is no accident, among as many places */
#define FOCUS_NEW (Focus){ .step = FocusWatches, .want = FOCUS_REST, .pause = FOCUS_PAUSE }

/* As iOS counts: 0 to 255, near things at the end. */
static inline uint32_t focus_told(uint32_t place) { return place <= FOCUS_LOW ? 0 : place >= FOCUS_HIGH ? 255 : (place - FOCUS_LOW) * 255 / (FOCUS_HIGH - FOCUS_LOW); }
static inline uint32_t focus_of_told(int told) { return FOCUS_LOW + (uint32_t)(told < 0 ? 0 : told > 255 ? 255 : told) * (FOCUS_HIGH - FOCUS_LOW) / 255; }
static inline bool focus_busy(const Focus *f) { return f->step != FocusWatches; }
static inline uint32_t focus_place(int64_t at) { return at < FOCUS_LOW ? FOCUS_LOW : at > FOCUS_HIGH ? FOCUS_HIGH : (uint32_t)at; }
static inline void focus_pass(Focus *f, FocusStep step, uint32_t from, uint32_t to) {
    f->step = step, f->want = f->next = from, f->last = to, f->count = 0, f->doubt = 0, f->looks = 0;
}
static inline void focus_search(Focus *f, bool whole) {
    if (!focus_busy(f)) f->from = f->want, f->searches++, f->top = 0;
    f->whole = whole, f->sure = false, f->frames = f->odd = f->still = 0;
    const uint32_t from = focus_place((int64_t)f->from - FOCUS_AROUND), to = focus_place((int64_t)f->from + FOCUS_AROUND);
    if (whole) focus_pass(f, FocusWide, FOCUS_LOW, FOCUS_HIGH);
    else if (f->close) focus_pass(f, FocusNarrow, focus_place((int64_t)f->from - 3 * FOCUS_NARROW), focus_place((int64_t)f->from + 3 * FOCUS_NARROW));
    else focus_pass(f, FocusWide, from, to);
    f->close = false;
}
/* Straight to a place, as somebody asked for. */
static inline void focus_go(Focus *f, uint32_t place) { f->want = focus_place(place), f->step = FocusGoes, f->found = true, f->sure = false, f->frames = 0, f->top = 0; }
static inline uint32_t focus_best(const Focus *f) {
    uint32_t best = 0;
    for (uint32_t i = 1; i < f->count; i++) if (f->sharp[i] > f->sharp[best]) best = i;
    return best;
}
/* While the light stays as it is, the grain is the same everywhere: what the greens have in common and what they differ by together stray less than the
 * one alone, by the root of two, and the mean of the other is taken off. */
static inline void focus_add(Focus *f, uint32_t lens, float plain, float grain, float doubt, float light) {
    if (f->count == FOCUS_MOST) return;
    if (!f->count || light < f->dimmest) f->dimmest = light;
    if (!f->count || light > f->brightest) f->brightest = light;
    f->at[f->count] = lens, f->plain[f->count] = plain, f->grain[f->count++] = grain, f->doubt = fmaxf(f->doubt, doubt);
    float mean = 0;
    for (uint32_t i = 0; i < f->count; i++) mean += f->grain[i] / (float)f->count;
    const bool same = f->brightest + 1 < (f->dimmest + 1) * 1.05f;
    for (uint32_t i = 0; i < f->count; i++) f->sharp[i] = f->plain[i] + (same ? f->grain[i] - mean : 0);
}
/* Each place with the ones next to it, one to two to one: an accident is alone, the right place is not. */
static inline void focus_smooth(Focus *f, uint32_t step) {
    float out[FOCUS_MOST];
    for (uint32_t i = 0; i < f->count; i++) {
        float sum = 2 * f->sharp[i], by = 2;
        for (uint32_t j = 0; j < f->count; j++) if (f->at[j] + step == f->at[i] || f->at[i] + step == f->at[j]) sum += f->sharp[j], by++;
        out[i] = sum / by;
    }
    memcpy(f->sharp, out, f->count * sizeof *out);
    f->doubt *= .75f;                   /* at the ends; .6 between */
}
/* The camera goes off, maybe in the middle of a search: what that one saw already is the start of the next one, which need not go the whole way then. */
static inline void focus_leave(Focus *f) {
    if (f->step == FocusNarrow) f->want = f->count > 2 ? f->at[focus_best(f)] : focus_place((int64_t)f->last - 3 * FOCUS_NARROW), f->found = f->close = true;
    if (f->step == FocusGoes && f->top > 0) f->close = true;
    if (f->step == FocusWide) {
        const uint32_t best = f->count ? focus_best(f) : 0;
        bool before = false, after = false;
        for (uint32_t i = 0; i < f->count; i++) if (f->sharp[i] < f->sharp[best] * .8f) { if (f->at[i] < f->at[best]) before = true; else after = true; }
        if (before && after) f->want = f->at[best], f->found = true; else f->want = f->from;
    }
    f->step = FocusWatches;
}
/* The top of the parabola through the best place and the ones next to it. */
static inline uint32_t focus_top(const Focus *f, uint32_t step) {
    const uint32_t best = focus_best(f);
    float left = 0, right = 0, middle = f->sharp[best];
    for (uint32_t i = 0; i < f->count; i++) {
        if (f->at[i] + step == f->at[best]) left = f->sharp[i];
        if (f->at[i] == f->at[best] + step) right = f->sharp[i];
    }
    const float bend = left - 2 * middle + right;
    if (left <= 0 || right <= 0 || bend >= 0) return f->at[best];
    return focus_place((int64_t)lroundf((float)f->at[best] + (float)step * .5f * (left - right) / bend));
}
/* A frame taken with the lens at `lens`, and not while it moved; true when a search has just ended. f->want is where the lens shall be. */
static inline bool focus_frame(Focus *f, uint32_t lens, bool moved, FocusSharp now) {
    f->frames++;
    if (f->step == FocusWatches) {
        if (moved || lens != f->want) return false;
        const float least = .01f + 2 * FOCUS_CLEAR * now.doubt, then = fmaxf(f->kept.coarse, 0) + least, by = (fmaxf(now.coarse, 0) + least) / then, light = (now.light + 8) / (f->kept.light + 8);
        const float change = (fmaxf(now.coarse, 0) + least) / (fmaxf(f->before.coarse, 0) + least), flash = (now.light + 8) / (f->before.light + 8);
        const bool odd = by < .6f || by > 1.7f || light < .5f || light > 2, still = change > .9f && change < 1.1f && flash > .9f && flash < 1.1f;
        f->before = now;
        f->odd = odd ? f->odd + 1 : 0, f->still = still ? f->still + 1 : 0;
        /* One search after the other, before something that does not stay as it is, helps nobody: each one waits longer. */
        f->quiet++;
        if (!f->held && f->odd >= FOCUS_PATIENCE && f->still >= FOCUS_PATIENCE && f->quiet >= f->pause) {
            f->pause = f->quiet >= 3 * f->pause ? FOCUS_PAUSE : focus_least(2 * f->pause, FOCUS_PAUSE_MOST);
            focus_search(f, !f->found);
        }
        return false;
    }
    /* A lens that does not arrive does not hold up anything for ever. */
    if (moved || lens != f->want) {
        if (f->frames < 200) return false;
        f->step = FocusWatches, f->found = false, f->kept = f->before = now, f->odd = f->quiet = 0;
        return true;
    }
    if (f->step == FocusGoes) {
        f->step = FocusWatches, f->kept = f->before = now, f->odd = f->still = f->quiet = 0;
        /* Less sharp than on the way: the camera moved. Once more, as soon as it is still. */
        if (f->top > 0 && now.fine + FOCUS_CLEAR * now.unsure < f->top * .6f && f->again < 1) f->again++, f->kept.coarse = now.coarse * 4 + 1, f->found = false; else f->again = 0;
        f->sure = f->found && f->top > 0;
        return true;
    }
    const uint32_t step = f->step == FocusWide ? FOCUS_WIDE : FOCUS_NARROW;
    /* Too little light for one frame to tell: the mean of a few. */
    if (!f->looks++) f->sum = (FocusSharp){ 0, 0, 0, 0, 0, 0, 0 };
    f->sum.coarse += now.coarse, f->sum.fine += now.fine, f->sum.light += now.light, f->sum.grain += now.grain, f->sum.dust += now.dust;
    f->sum.doubt = hypotf(f->sum.doubt, now.doubt), f->sum.unsure = hypotf(f->sum.unsure, now.unsure);
    const bool wide = f->step == FocusWide;
    if (f->looks < FOCUS_LOOKS && (wide ? now.doubt > FOCUS_DIM : now.unsure > 2 * FOCUS_DIM)) return false;
    const float part = 1 / (float)f->looks;
    f->looks = 0;
    focus_add(f, lens, part * (wide ? f->sum.coarse : f->sum.fine), part * (wide ? f->sum.grain : f->sum.dust), part * (wide ? f->sum.doubt : f->sum.unsure), part * f->sum.light);
    uint32_t best = focus_best(f);
    const uint32_t n = f->count;
    float least = f->sharp[0];
    uint32_t low = f->at[0], high = f->at[0];
    for (uint32_t i = 0; i < n; i++) least = f->sharp[i] < least ? f->sharp[i] : least, low = f->at[i] < low ? f->at[i] : low, high = f->at[i] > high ? f->at[i] : high;
    bool clear = f->sharp[best] - least > FOCUS_CLEAR * f->doubt;
    /* Well past the top: the rest of the way is spared. */
    const bool past = clear && f->step == FocusWide && n > best + 2 && f->sharp[best] > least * 1.5f && f->sharp[n - 1] < f->sharp[best] * .5f && f->sharp[n - 2] < f->sharp[best] * .5f && f->sharp[n - 3] < f->sharp[best] * .8f;
    if (n < FOCUS_MOST) {
        if (f->next + step <= f->last && !past) { f->want = f->next += step; return false; }
        f->next = f->last;
        /* The best at an end of what was seen: a little further. */
        if (clear && f->at[best] == high && high + step <= FOCUS_HIGH) { f->want = high + step; return false; }
        if (clear && f->at[best] == low && low >= FOCUS_LOW + step) { f->want = low - step; return false; }
    }
    /* All places are seen. Where the grain is heard, each one is taken with its neighbours. */
    const bool grainy = f->sharp[best] - least < 4 * FOCUS_CLEAR * f->doubt;
    if (grainy) {
        focus_smooth(f, step), best = focus_best(f), least = f->sharp[0];
        for (uint32_t i = 1; i < n; i++) least = fminf(least, f->sharp[i]);
        clear = f->sharp[best] - least > FOCUS_CLEAR * f->doubt;
    }
    if (f->step == FocusNarrow) {
        /* Too dark for the narrow steps: what the wide ones found is near enough. */
        const uint32_t top = focus_top(f, step), off = top > f->about ? top - f->about : f->about - top;
        f->want = clear || (f->sharp[best] - least > 2 * f->doubt && off <= 3 * FOCUS_NARROW) ? top : f->about, f->step = FocusGoes, f->found = true, f->top = fmaxf(f->sharp[best], 1e-6f);
        return false;
    }
    if (!clear || f->sharp[best] < least * 1.25f) {        /* nothing to see: a wall, or darkness */
        if (!f->whole) { f->whole = true, focus_pass(f, FocusWide, FOCUS_LOW, FOCUS_HIGH); return false; }
        f->want = f->from, f->step = FocusGoes, f->found = false;
        return false;
    }
    const uint32_t top = f->about = focus_top(f, step);
    focus_pass(f, FocusNarrow, focus_place((int64_t)top - 3 * FOCUS_NARROW), focus_place((int64_t)top + 3 * FOCUS_NARROW));
    return false;
}
#endif
