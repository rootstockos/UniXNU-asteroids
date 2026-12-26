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
 * two pixels, which find it exactly. light: the mean above black. */
typedef struct { float coarse, fine, light; } FocusSharp;
static inline uint32_t focus_least(uint32_t a, uint32_t b) { return a < b ? a : b; }
static __attribute__((unused)) FocusSharp focus_sharp(const PictureSource *in, FocusWindow w) {
    enum { MOST = PICTURE_MAX_SENSOR / 2, BLOCK = 4 };
    uint16_t line[2][PICTURE_MAX_SENSOR + 8];
    uint16_t cells[2][MOST];
    uint32_t blocks[2][MOST / BLOCK] = { { 0 } };
    uint32_t left = focus_least(w.left, 900) * in->width / 1000 & ~7u, right = focus_least(w.right, 1000) * in->width / 1000 & ~7u;
    uint32_t top = focus_least(w.top, 900) * in->height / 1000 & ~7u, bottom = focus_least(w.bottom, 1000) * in->height / 1000 & ~7u;
    FocusSharp s = { 0, 0, 0 };
    if (in->width > PICTURE_MAX_SENSOR) return s;
    if (right < left + 64) right = left + 64 < in->width ? left + 64 : in->width & ~7u, left = right - 64;
    if (bottom < top + 64) bottom = top + 64 < in->height ? top + 64 : in->height & ~7u, top = bottom - 64;
    const uint32_t count = (right - left) / 2, wide = count / BLOCK, rows = (bottom - top) / 2;
    uint64_t fine = 0, coarse = 0, light = 0, fines = 0, coarses = 0;
    for (uint32_t y = 0; y < rows; y++) {
        const uint8_t *at = in->raw + (size_t)(top + 2 * y) * in->stride + left / 4 * 5;
        /* picture_unpack() reads up to six bytes past the last pixels it is asked for: within the frame, but for its very end. */
        for (int i = 0; i < 2; i++) picture_unpack(at + i * in->stride, line[i], 2 * count);
        uint16_t *restrict now = cells[y & 1];
        const uint16_t *restrict above = cells[~y & 1];
        for (uint32_t x = 0; x < count; x++) now[x] = (uint16_t)(line[0][2 * x + 1] + line[1][2 * x]);
        uint32_t sum = 0, all = 0;           /* 1024 differences of two sums of two pixels just fit */
        for (uint32_t x = 0; x + 1 < count; x++) { int d = now[x + 1] - now[x]; sum += (uint32_t)(d * d); }
        fine += sum, fines += count - 1, sum = 0;
        if (y) { for (uint32_t x = 0; x < count; x++) { int d = now[x] - above[x]; sum += (uint32_t)(d * d); } fine += sum, fines += count; }
        uint32_t *restrict block = blocks[y / BLOCK & 1];
        const uint32_t *restrict before = blocks[~(y / BLOCK) & 1];
        if (y % BLOCK == 0) memset(block, 0, sizeof blocks[0]);
        for (uint32_t x = 0; x < wide * BLOCK; x++) block[x / BLOCK] += now[x];
        if (y % BLOCK != BLOCK - 1) continue;
        for (uint32_t x = 0; x < wide; x++) all += block[x];
        light += all;
        for (uint32_t x = 0; x + 1 < wide; x++) { int64_t d = (int64_t)block[x + 1] - block[x]; coarse += (uint64_t)(d * d); }
        coarses += wide - 1;
        if (y >= BLOCK) { for (uint32_t x = 0; x < wide; x++) { int64_t d = (int64_t)block[x] - before[x]; coarse += (uint64_t)(d * d); } coarses += wide; }
    }
    s.light = (float)light / (float)(wide * BLOCK * rows) / 2 - PICTURE_BLACK;
    const float by = s.light < 2 ? 2 : s.light, one = 1e6f / (by * by * 4);
    s.fine = (float)fine / (float)fines * one;
    s.coarse = (float)coarse / (float)coarses / (BLOCK * BLOCK * BLOCK * BLOCK) * one;
    return s;
}

/* The search: along the whole way or around where the lens is, in wide steps, then in narrow ones around the best, and to the top of the curve
 * through the best three. While it looks for nothing it watches: when what it sees stays another for a while and is still, it searches anew.
 * Positions are the lens driver's; the ends are left out. On the phone a room was sharp at 395 (main) and 515 (tele), and what is near at 750. */
enum { FOCUS_LOW = 208, FOCUS_HIGH = 960, FOCUS_REST = 512, FOCUS_WIDE = 48, FOCUS_NARROW = 12, FOCUS_AROUND = 144, FOCUS_MOST = 40, FOCUS_PATIENCE = 6 };
typedef enum { FocusWatches, FocusWide, FocusNarrow, FocusGoes } FocusStep;
typedef struct {
    FocusStep step;
    bool whole, found, held;            /* found: the last search had a result; held: no search but when asked */
    bool sure;                          /* the lens is where the last search found something, and no other one has begun */
    bool close;                         /* the last search was left when only the narrow steps were missing */
    uint32_t want, from, next, last, count, frames, odd, still;
    uint32_t at[FOCUS_MOST];
    float sharp[FOCUS_MOST];
    FocusSharp kept, before;            /* where the last search ended; the frame before */
    float top;                          /* the best of the narrow steps */
    uint32_t searches, again;
    uint32_t quiet, pause;              /* looks since the last search; how many it takes for the next one */
} Focus;
enum { FOCUS_PAUSE = 8, FOCUS_PAUSE_MOST = 48 };
#define FOCUS_NEW (Focus){ .step = FocusWatches, .want = FOCUS_REST, .pause = FOCUS_PAUSE }

/* As iOS counts: 0 to 255, near things at the end. */
static inline uint32_t focus_told(uint32_t place) { return place <= FOCUS_LOW ? 0 : place >= FOCUS_HIGH ? 255 : (place - FOCUS_LOW) * 255 / (FOCUS_HIGH - FOCUS_LOW); }
static inline uint32_t focus_of_told(int told) { return FOCUS_LOW + (uint32_t)(told < 0 ? 0 : told > 255 ? 255 : told) * (FOCUS_HIGH - FOCUS_LOW) / 255; }
static inline bool focus_busy(const Focus *f) { return f->step != FocusWatches; }
static inline uint32_t focus_place(int64_t at) { return at < FOCUS_LOW ? FOCUS_LOW : at > FOCUS_HIGH ? FOCUS_HIGH : (uint32_t)at; }
static inline void focus_pass(Focus *f, FocusStep step, uint32_t from, uint32_t to) {
    f->step = step, f->want = f->next = from, f->last = to, f->count = 0;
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
        const float then = f->kept.coarse > .01f ? f->kept.coarse : .01f, by = now.coarse / then, light = (now.light + 8) / (f->kept.light + 8);
        const float change = now.coarse / (f->before.coarse > .01f ? f->before.coarse : .01f), flash = (now.light + 8) / (f->before.light + 8);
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
        if (f->top > 0 && now.fine < f->top * .6f && f->again < 1) f->again++, f->kept.coarse = now.coarse * 4 + 1, f->found = false; else f->again = 0;
        f->sure = f->found && f->top > 0;
        return true;
    }
    const uint32_t step = f->step == FocusWide ? FOCUS_WIDE : FOCUS_NARROW;
    if (f->count < FOCUS_MOST) f->at[f->count] = lens, f->sharp[f->count++] = f->step == FocusWide ? now.coarse : now.fine;
    const uint32_t best = focus_best(f), n = f->count;
    float least = f->sharp[0];
    uint32_t low = f->at[0], high = f->at[0];
    for (uint32_t i = 0; i < n; i++) least = f->sharp[i] < least ? f->sharp[i] : least, low = f->at[i] < low ? f->at[i] : low, high = f->at[i] > high ? f->at[i] : high;
    /* Well past the top: the rest of the way is spared. */
    const bool past = f->step == FocusWide && n > best + 2 && f->sharp[best] > least * 1.5f && f->sharp[n - 1] < f->sharp[best] * .5f && f->sharp[n - 2] < f->sharp[best] * .5f && f->sharp[n - 3] < f->sharp[best] * .8f;
    if (n < FOCUS_MOST) {
        if (f->next + step <= f->last && !past) { f->want = f->next += step; return false; }
        f->next = f->last;
        /* The best at an end of what was seen: a little further. */
        if (f->at[best] == high && high + step <= FOCUS_HIGH) { f->want = high + step; return false; }
        if (f->at[best] == low && low >= FOCUS_LOW + step) { f->want = low - step; return false; }
    }
    if (f->step == FocusNarrow) {
        f->want = focus_top(f, step), f->step = FocusGoes, f->found = true, f->top = f->sharp[best];
        return false;
    }
    if (f->sharp[best] < least * 1.25f) {        /* nothing to see: a wall, or darkness */
        if (!f->whole) { f->whole = true, focus_pass(f, FocusWide, FOCUS_LOW, FOCUS_HIGH); return false; }
        f->want = f->from, f->step = FocusGoes, f->found = false;
        return false;
    }
    const uint32_t top = focus_top(f, step);
    focus_pass(f, FocusNarrow, focus_place((int64_t)top - 3 * FOCUS_NARROW), focus_place((int64_t)top + 3 * FOCUS_NARROW));
    return false;
}
#endif
