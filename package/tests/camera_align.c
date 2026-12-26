/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraAlign.h: two cameras look at a made-up place, the tele one a little beside, turned, larger, darker, blurred and with grain. */
#include <stdio.h>
#include "../../hal/CameraAlign.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { MW = 2040, TW = 2048, H = 1536 };

static uint32_t seed = 1;
static float chance(void) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (float)(seed >> 8) / 16777216.f; }
/* Noise of all sizes, 0 to 1, smooth between its points. */
static float lattice(int x, int y, uint32_t k) { uint32_t n = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + k * 2246822519u; n = (n ^ n >> 13) * 1274126177u; return (float)((n ^ n >> 16) & 65535) / 65535; }
static float scenery(float x, float y, uint32_t k) {
    float sum = 0, by = .5f;
    for (float size = 400; size > 7; size /= 2, by *= .72f) {
        const float u = x / size + 1000, v = y / size + 1000; const int i = (int)u, j = (int)v; float a = u - (float)i, b = v - (float)j;
        a = a * a * (3 - 2 * a), b = b * b * (3 - 2 * b);
        sum += by * ((lattice(i, j, k) * (1 - a) + lattice(i + 1, j, k) * a) * (1 - b) + (lattice(i, j + 1, k) * (1 - a) + lattice(i + 1, j + 1, k) * a) * b - .5f);
    }
    return fminf(fmaxf(.5f + sum, .02f), 1);
}
static float size_ = 230;       /* half of the near thing */
enum { Plain = 0, Flat = 100, Stripes, NearThing };
/* What the main camera sees at x, y values from its middle; `off`: how much further the near thing is moved in the tele picture. */
static float light_at(float x, float y, uint32_t kind, float off) {
    if (kind == Flat) return .4f;
    if (kind == Stripes) return sinf(x * 6.2831853f / 130) > 0 ? .7f : .3f;
    if (kind == NearThing) { if (fabsf(x - off) < size_ && fabsf(y) < size_) return scenery(x - off, y, 7); return .8f * scenery(x, y, 8); }
    return scenery(x, y, kind);
}
typedef struct { PictureSmall small; uint32_t width; } Eye;
static void eye_free(Eye *e) { free(e->small.cells[0]); }
/* full: the light of a value, of 255; grain: of a value; blur: cells. main: its place is the middle. */
static Eye look(uint32_t width, bool tele, AlignPlace p, uint32_t kind, float full, float grain, int blur, float off) {
    Eye e = { .width = width };
    picture_small_at(&e.small, malloc(picture_small_values(width, H) * 2), width, H);
    const int w = (int)e.small.width[0], h = (int)e.small.height[0];
    float *v = malloc((size_t)(w * h) * sizeof(float));
    const float c = cosf(p.turn) / p.scale, s = sinf(p.turn) / p.scale;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        float sum = 0;
        for (int i = 0; i < 4; i++) {
            const float dx = 4 * (float)x + 1 + 2 * (float)(i & 1) - (float)width / 2, dy = 4 * (float)y + 1 + (float)(i & 2) - H / 2;
            sum += tele ? light_at(c * dx - s * dy + p.right * MW, c * dy + s * dx + p.down * MW, kind, off) : light_at(dx, dy, kind, 0);
        }
        const float r = hypotf((float)x / (float)w - .5f, (float)y / (float)h - .5f);
        v[y * w + x] = sum / 4 * full * (1 - (tele ? .9f : .5f) * r * r);       /* darker corners */
    }
    for (int again = 0; again < blur; again++) for (int y = 1; y < h - 1; y++) for (int x = 1; x < w - 1; x++) v[y * w + x] = (v[y * w + x] * 2 + v[y * w + x - 1] + v[y * w + x + 1] + v[(y - 1) * w + x] + v[(y + 1) * w + x]) / 6;
    for (int i = 0; i < w * h; i++) e.small.cells[0][i] = (uint16_t)fmaxf(0, 16 * (16 + v[i]) + 4 * grain * (chance() + chance() + chance() + chance() - 2) * 1.73f);
    free(v);
    picture_small_rest(&e.small);
    return e;
}
static AlignMatch pair(AlignPlace p, uint32_t kind, uint32_t other, float light, float grain, int blur, float off) {
    Eye a = look(MW, false, p, kind, light, grain, 0, 0), b = look(TW, true, p, other, light * .6f, grain, blur, off);
    AlignMatch m = align_match(&a.small, &b.small, align_window(FOCUS_MIDDLE));
    eye_free(&a), eye_free(&b);
    return m;
}
/* The largest error in the tele picture, corners included, in widths of it. */
static float wrong(AlignPlace a, AlignPlace b) {
    float most = 0;
    for (int i = 0; i < 4; i++) {
        const float x = i & 1 ? .5f : -.5f, y = i & 2 ? .375f : -.375f;
        const float ax = (x * cosf(a.turn) - y * sinf(a.turn)) / a.scale + a.right, ay = (y * cosf(a.turn) + x * sinf(a.turn)) / a.scale + a.down;
        const float bx = (x * cosf(b.turn) - y * sinf(b.turn)) / b.scale + b.right, by = (y * cosf(b.turn) + x * sinf(b.turn)) / b.scale + b.down;
        most = fmaxf(most, hypotf(ax - bx, ay - by) * a.scale);
    }
    return most;
}

static AlignWhen at(uint32_t lens) { static double time; return (AlignWhen){ lens, true, time += 300 }; }
/* What the phone measured on 2026-12-26 (cap12), in thousandths and hundredths of a percent: nine switches with something some metres away, five with
 * something half a metre away. 448, 688 and 352 are wide steps of a search that was not done. clear: the comparison found it, but for the enlargement. */
static void phone_tests(void) {
    static const struct { uint32_t lens; bool sure; int scale, right, down; bool clear; } was[] = {
        { 387, true, 1993, -62, 182, true }, { 389, true, 1967, -66, 195, true }, { 388, true, 1966, -69, 182, true }, { 384, true, 1972, -84, 192, true }, { 385, true, 1964, -74, 197, true },
        { 383, true, 1968, -98, 160, true }, { 416, true, 1946, -86, 177, true }, { 378, true, 1956, -98, 184, true }, { 381, true, 1980, -79, 157, false },
        { 448, false, 1952, -155, 399, true }, { 688, false, 1852, -128, 384, false }, { 352, false, 2000, -138, 401, true }, { 430, true, 1895, -172, 450, true }, { 461, true, 1924, -113, 436, true } };
    enum { All = sizeof was / sizeof was[0], Near = 9 };
    /* Whether the lens was done is not known of the others with something near: each way has to do. */
    for (int unsure = 0; unsure < 8; unsure++) for (int gap = 4; gap <= 12; gap += 4) {
        AlignModel m = ALIGN_NEW;
        float far = 0, near = 0, wide = 0;
        for (int n = 0; n < All; n++) {
            const bool sure = was[n].sure && !(n == 12 && unsure & 1) && !(n == 13 && unsure & 2) && !(n < Near && unsure & 4);
            const AlignWhen w = { was[n].lens, sure, 1000 + n * gap + (n >= Near ? 60 : 0) };
            const AlignPlace p = { (float)was[n].scale / 1000, 0, (float)was[n].right / 10000, (float)was[n].down / 10000 }, e = align_expect(&m, w);
            const float off = hypotf(e.right - p.right, e.down - p.down);
            if (getenv("VERBOSE")) printf("%d/%d s: lens %u%s, %.2f%% %.2f%%, shown %.2f%% %.2f%% x%.3f, off %.2f%%\n", unsure, gap, w.lens, sure ? "" : "?", p.right * 100, p.down * 100, e.right * 100, e.down * 100, e.scale, off * 100);
            if (n && n < Near) far = fmaxf(far, off); else if (n > Near) near = fmaxf(near, off);
            wide = fmaxf(wide, hypotf(e.right, e.down));
            CHECK(p.scale > ALIGN_LEAST && p.scale < ALIGN_MOST, "x%.3f", p.scale);
            if (was[n].clear) CHECK(align_learn(&m, p, w), "%d was refused", n);
        }
        CHECK(far < .005f && near < .012f && wide < .055f, "far things off by %.2f%%, near ones by %.2f%%, moved by %.2f%%; %d, %d s", far * 100, near * 100, wide * 100, unsure, gap);
        if (!unsure && gap == 8) printf("camera align: the phone's switches: off by %.2f%% with far things, %.2f%% with near ones, of the 1x picture\n", far * 100, near * 100);
        /* Later, before something far again: what was near is forgotten. */
        const AlignPlace e = align_expect(&m, (AlignWhen){ 385, true, 3000 });
        /* Without one lens position that was sure with something far it cannot know; it has to be better than nothing done, though. */
        const float again = hypotf(e.right + .0075f, e.down - .0185f);
        CHECK(again < (unsure & 4 ? .0185f : .006f), "far again: off by %.2f%%; %d, %d s", again * 100, unsure, gap);
    }
}
/* A later run: near things, a very near one with the lens where it is for far ones, then far things again. The first of each cannot be known. */
static void distance_tests(void) {
    static const struct { int time; uint32_t lens; int scale, right, down; bool other; } was[] = {
        { 26, 267, 2022, -138, 423, true }, { 36, 267, 1996, -150, 418, false }, { 58, 390, 1956, -106, 696, true }, { 70, 390, 1964, -103, 665, false }, { 76, 390, 1964, -113, 677, false },
        { 80, 390, 1966, -103, 660, false }, { 84, 390, 1962, -111, 650, false }, { 88, 390, 1958, -123, 667, false }, { 92, 390, 1964, -111, 660, false }, { 160, 376, 2011, -167, 66, true },
        { 168, 376, 1982, -101, 128, false }, { 174, 376, 1982, -86, 145, false }, { 178, 376, 1976, -89, 150, false }, { 184, 376, 1980, -91, 148, false } };
    float most = 0, first = 0;
    AlignModel m = ALIGN_NEW;
    for (int round = 0; round < 3; round++) for (int n = 0; n < (int)(sizeof was / sizeof was[0]); n++) {
        const AlignWhen w = { was[n].lens, true, 1000 + round * 250 + was[n].time };
        const AlignPlace p = { (float)was[n].scale / 1000, 0, (float)was[n].right / 10000, (float)was[n].down / 10000 }, e = align_expect(&m, w);
        const float off = hypotf(e.right - p.right, e.down - p.down);
        if (getenv("VERBOSE")) printf("round %d: lens %u, %.2f%% %.2f%%, shown %.2f%% %.2f%%, off %.2f%%, lens wrong by %.2f%%\n", round, w.lens, p.right * 100, p.down * 100, e.right * 100, e.down * 100, off * 100, sqrtf(m.spread) * 100);
        if (was[n].other) first = fmaxf(first, off); else most = fmaxf(most, off);
        align_learn(&m, p, w);
    }
    CHECK(most < .011f && first < .06f, "the same thing again off by %.2f%%, another one by %.2f%%", most * 100, first * 100);
    printf("camera align: after another distance: off by %.2f%% at the first switch, %.2f%% after it\n", first * 100, most * 100);
}
/* Going from something far to something near and back, with a lens that is done at some switches and not at others. */
static void search_tests(void) {
    float sum = 0, all = 0; int count = 0;
    for (int turn = 0; turn < 20; turn++) {
        AlignModel m = ALIGN_NEW;
        const float far[2] = { -.0075f, .0185f }, slope[2] = { -.015f + .01f * chance(), .06f + .04f * chance() };
        double time = 0; float lost = 0, known = 0;
        for (int n = 0; n < 60; n++) {
            const bool sure = chance() < .5f, same = n % 5;
            static float u; if (!same) u = -.05f + 1.0f * chance();
            const uint32_t lens = sure ? (uint32_t)(ALIGN_FAR + u * ALIGN_WAY) : FOCUS_LOW + 48 * (uint32_t)(chance() * 15);
            const AlignWhen w = { lens, sure, time += same ? 5 : 40 };
            const AlignPlace p = { 1.97f - .05f * u, 0, far[0] + u * slope[0] + .002f * (chance() - .5f), far[1] + u * slope[1] + .002f * (chance() - .5f) }, e = align_expect(&m, w);
            const float off = hypotf(e.right - p.right, e.down - p.down);
            if (n >= 20 && same) lost = fmaxf(lost, off);
            if (n >= 20 && sure && !same) known = fmaxf(known, off), sum += off, all += hypotf(p.right, p.down), count++;
            CHECK(align_learn(&m, p, w), "%d refused", n);
        }
        /* Something else, nearer than all before: it only goes a part of the way. */
        CHECK(lost < .008f && known < .035f, "the same thing again: off by %.2f%%; another one with a lens that is done %.2f%%", lost * 100, known * 100);
    }
    CHECK(sum / (float)count < .01f && sum < all / 5, "another thing: off by %.2f%% of %.2f%%", sum / (float)count * 100, all / (float)count * 100);
    if (getenv("VERBOSE")) printf("another thing: off by %.2f%% of %.2f%%, %d switches\n", sum / (float)count * 100, all / (float)count * 100, count);
    /* A steep slope from two places near each other does not lead on for ever; a search's step does not count at all. */
    AlignModel m = ALIGN_NEW;
    for (int n = 0; n < 40; n++) align_learn(&m, (AlignPlace){ 1.95f, 0, 0, n & 1 ? .04f : .018f }, at(n & 1 ? 450 : 385));
    const float seen = align_expect(&m, at(450)).down, beyond = align_expect(&m, at(900)).down;
    CHECK(seen > .032f && beyond < seen + .03f && beyond > seen, "%.2f%% at 450, %.2f%% at 900", seen * 100, beyond * 100);
    const AlignWhen w = { 900, false, m.then.time + 4 };
    CHECK(fabsf(align_expect(&m, w).down - m.last.down) < .004f, "a step of a search: %.2f%%", align_expect(&m, w).down * 100);
    Focus f = FOCUS_NEW; f.want = 385, f.found = f.sure = true;
    focus_search(&f, false); CHECK(!f.sure && f.want != 385, "a search that goes on is not sure");
    focus_leave(&f); CHECK(!f.sure && f.want == 385 && !focus_busy(&f), "left at %u", f.want);
}
static void model_tests(void) {
    for (int turn = 0; turn < 20; turn++) {
        AlignModel m = ALIGN_NEW;
        const AlignPlace far = { 1.9f + .15f * chance(), .02f * (chance() - .5f), .06f * (chance() - .5f), .06f * (chance() - .5f) };
        const float slope[2] = { .04f * (chance() - .5f), .02f * (chance() - .5f) };
        float error = 0, first = 0;
        for (int n = 0; n < 14; n++) {
            const uint32_t lens = 390 + (uint32_t)(chance() * 380);
            const float u = ((float)lens - ALIGN_FAR) / ALIGN_WAY;
            AlignPlace p = { far.scale + .004f * (chance() - .5f), far.turn, far.right + u * slope[0] + .004f * (chance() - .5f), far.down + u * slope[1] + .004f * (chance() - .5f) };
            const AlignPlace e = align_expect(&m, at(lens));
            const float off = hypotf(e.right - far.right - u * slope[0], e.down - far.down - u * slope[1]);
            if (n == 1) first = off;
            if (n >= 8) error = fmaxf(error, off);
            if (n == 6) { AlignPlace odd = p; odd.right += .07f; const AlignModel was = m; CHECK(!align_learn(&m, odd, at(lens)) && m.at[0] == was.at[0], "a wrong one was taken"); CHECK(fabsf(align_expect(&m, (AlignWhen){ lens, true, m.then.time + 8 }).right - odd.right) < .01f, "a switch was forgotten"); m = was; }
            CHECK(align_learn(&m, p, at(lens)), "%d: a right one was refused", n);
        }
        CHECK(first < .025f && error < .005f, "after one %.2f%%, after eight %.2f%%", first * 100, error * 100);
        CHECK(fabsf(m.scale - far.scale) < .004f, "scale %.3f, not %.3f", m.scale, far.scale);
        double kept[ALIGN_KEPT]; AlignModel again = ALIGN_NEW;
        align_kept(&m, kept);
        CHECK(align_again(&again, kept), "kept"); m.last = again.last, m.then = again.then; CHECK(!memcmp(&m, &again, sizeof m), "kept as it was");
        for (int i = 0; i < ALIGN_KEPT; i++) for (int k = 0; k < 2; k++) { double wrong[ALIGN_KEPT]; memcpy(wrong, kept, sizeof kept); wrong[i] = k ? NAN : 1e9; CHECK(!align_again(&again, wrong), "%d taken", i); }
        /* Another camera module: after three it starts anew, and is shown right from the second switch on. */
        for (int n = 0; n < 12; n++) {
            const AlignPlace new = { 2.1f, 0, far.right + .1f, far.down };
            align_learn(&m, new, at(420));
            const float late = fabsf(align_expect(&m, at(420)).right - new.right), soon = fabsf(align_expect(&m, (AlignWhen){ 420, true, m.then.time + 8 }).right - new.right);
            CHECK(soon < .01f && (n < 3 || late < .04f) && (n < 11 || late < .012f), "stays with the old one: after %d off by %.2f%%, soon after it %.2f%%", n + 1, late * 100, soon * 100);
        }
    }
}
static void view_tests(void) {
    const AlignPlace p = { 2.1f, 0, .06f, -.05f };
    PictureView v = align_view(p, 1, MW, TW);
    CHECK(v.zoom == 1 && !v.right && !v.down, "1x is not as it was");
    v = align_view(p, 2, MW, TW);
    /* Half as wide as what is delivered is as wide as the tele picture. */
    CHECK(fabsf((MW - 1) / v.zoom / 2 - (TW - 1) / p.scale) < .01f && fabsf(v.right - .06f * MW) < .01f && fabsf(v.down + .05f * MW) < .01f, "%f %f %f", v.zoom, v.right, v.down);
    /* One point of the picture stays where it is on the screen, at every zoom: also in the steps iOS takes for a tap on 2x. */
    const float steps[] = { 1.0969f, 1.25f, 1.554f, 1.6728f, 1.7659f, 1.8362f, 1.9245f, 1.9678f };
    const float still = v.right / (1 - 1 / (2 * v.zoom));
    for (int i = 0; i < 8; i++) {
        v = align_view(p, steps[i], MW, TW);
        const float at = (still - v.right) * v.zoom * steps[i] / MW, first = still / MW;
        CHECK(fabsf(at - first) < .004f, "at %.2f the point is at %.2f%% of the screen, at 1x at %.2f%%", steps[i], at * 100, first * 100);
    }
    /* What is learned meanwhile comes little by little. */
    AlignPlace now = p; const AlignPlace to = { 2, 0, 0, 0 }; float step = 0;
    for (int i = 0; i < 16; i++) { const AlignPlace next = align_ease(now, to); step = fmaxf(step, fabsf(next.right - now.right)); now = next; }
    CHECK(step < .016f && fabsf(now.right) < .001f && fabsf(now.scale - 2) < .002f && align_ease((AlignPlace){ 0 }, p).right == p.right, "eased by %.2f%%, %.2f%% left", step * 100, now.right * 100);
    float before = 0;
    for (float z = 1; z < 2; z += .01f) {
        v = align_view(p, z, MW, TW);
        CHECK(v.right >= before && v.right - before < 4, "a jump at %.2f: %.2f to %.2f", z, before, v.right); before = v.right;
        const float half = (MW - 1) / v.zoom / z / 2;
        CHECK(MW / 2.f + v.right + half < MW && MW / 2.f + v.right - half > 0 && fabsf(v.down) + half * .75f < H / 2.f, "beyond the edge at %.2f", z);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) { model_tests(), phone_tests(), distance_tests(), search_tests(), view_tests(); printf("camera align: what is learned: %s\n", bad ? "FAILED" : "ok"); return bad != 0; }
    /* A part of the scenes for each process. */
    const int which = atoi(argv[1]), all = atoi(argv[2]);
    static const struct { const char *name; float light, grain; int blur; float most; } ways[] = {
        { "bright", 160, 1, 0, .004f }, { "dim", 40, 3, 0, .006f }, { "dark", 12, 5, 0, .012f }, { "out of focus", 120, 1, 60, .012f } };
    float worst[4] = { 0 }, least = 1, rival = -1;
    int found = 0, asked = 0;
    for (int n = which; n < 24; n += all) {
        seed = (uint32_t)n * 7919 + 1; for (int i = 0; i < 9; i++) chance();
        const AlignPlace p = { 1.88f + .25f * chance(), .06f * (chance() - .5f), .12f * (chance() - .5f), .12f * (chance() - .5f) };
        const int way = n % 4;
        const AlignMatch m = pair(p, (uint32_t)n + 10, (uint32_t)n + 10, ways[way].light, ways[way].grain, ways[way].blur, 0);
        const float off = wrong(p, m.place);
        asked++, found += m.good;
        if (getenv("VERBOSE")) printf("%s: x%.3f turned %.3f at %.3f %.3f -> x%.3f %.3f %.3f %.3f, like %.2f rival %.2f, off %.2f%%\n", ways[way].name, p.scale, p.turn, p.right, p.down, m.place.scale, m.place.turn, m.place.right, m.place.down, m.like, m.rival, off * 100);
        if (m.good) { worst[way] = fmaxf(worst[way], off); least = fminf(least, m.like); rival = fmaxf(rival, m.rival); CHECK(off < ways[way].most, "%s, scene %d: off by %.2f%%", ways[way].name, n, off * 100); }
        else CHECK(false, "%s, scene %d: not found, like %.2f, rival %.2f", ways[way].name, n, m.like, m.rival);
        /* Another scene, nothing to see, and what looks the same everywhere: no answer is the right one. */
        if (n < 12) { const AlignMatch o = pair(p, (uint32_t)n + 10, (uint32_t)n + 50, 120, 1, 0, 0); CHECK(!o.good, "another scene %d: like %.2f, rival %.2f", n, o.like, o.rival); }
        if (n < 6) { const AlignMatch o = pair(p, Flat, Flat, n < 3 ? 120 : 10, 4, 0, 0); CHECK(!o.good, "a wall %d: like %.2f, rival %.2f", n, o.like, o.rival); }
        if (n >= 6 && n < 9) { const AlignMatch o = pair(p, Stripes, Stripes, 120, 1, 0, 0); CHECK(!o.good, "stripes %d: like %.2f, rival %.2f", n, o.like, o.rival); }
        /* Something near in the middle, before a wall far away: the near one decides. */
        if (n >= 8 && n < 12) {
            const AlignPlace q = { 2.09f, .01f, .01f, .01f };
            size_ = n & 1 ? 100 : 180;      /* a fifth and a third of the tele picture's width */
            const AlignMatch o = pair(q, NearThing, NearThing, 120, 1, 0, 50);
            CHECK(o.good && fabsf(o.place.right - (q.right - 50.f / MW)) < .004f && fabsf(o.place.down - q.down) < .004f, "near: %.3f %.3f x%.3f, like %.2f rival %.2f", o.place.right, o.place.down, o.place.scale, o.like, o.rival);
        }
    }
    printf("camera align %d: %s, %d of %d found, off by %.2f %.2f %.2f %.2f%% (bright, dim, dark, out of focus), like >= %.2f, rival <= %.2f\n", which, bad ? "FAILED" : "ok", found, asked, worst[0] * 100, worst[1] * 100, worst[2] * 100, worst[3] * 100, least, rival);
    return bad != 0;
}
