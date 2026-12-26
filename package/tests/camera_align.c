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
enum { Plain = 0, Flat = 100, Stripes, NearThing };
/* What the main camera sees at x, y values from its middle; `off`: how much further the near thing is moved in the tele picture. */
static float light_at(float x, float y, uint32_t kind, float off) {
    if (kind == Flat) return .4f;
    if (kind == Stripes) return sinf(x * 6.2831853f / 130) > 0 ? .7f : .3f;
    if (kind == NearThing) { if (fabsf(x - off) < 230 && fabsf(y) < 230) return scenery(x - off, y, 7); return .8f * scenery(x, y, 8); }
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
    AlignMatch m = align_match(&a.small, &b.small, FOCUS_MIDDLE);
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

static void model_tests(void) {
    for (int turn = 0; turn < 20; turn++) {
        AlignModel m = ALIGN_NEW;
        const AlignPlace far = { 2.0f + .15f * chance(), .02f * (chance() - .5f), .06f * (chance() - .5f), .06f * (chance() - .5f) };
        const float slope[2] = { .04f * (chance() - .5f), .02f * (chance() - .5f) };
        float error = 0, first = 0;
        for (int n = 0; n < 14; n++) {
            const uint32_t lens = 390 + (uint32_t)(chance() * 380);
            const float u = align_way(lens);
            AlignPlace p = { far.scale + .004f * (chance() - .5f), far.turn, far.right + u * slope[0] + .004f * (chance() - .5f), far.down + u * slope[1] + .004f * (chance() - .5f) };
            const AlignPlace e = align_expect(&m, lens);
            const float off = hypotf(e.right - far.right - u * slope[0], e.down - far.down - u * slope[1]);
            if (n == 1) first = off;
            if (n >= 8) error = fmaxf(error, off);
            if (n == 6) { AlignPlace odd = p; odd.right += .07f; const AlignModel was = m; CHECK(!align_learn(&m, odd, lens) && m.at[0] == was.at[0], "a wrong one was taken"); }
            CHECK(align_learn(&m, p, lens), "%d: a right one was refused", n);
        }
        CHECK(first < .025f && error < .005f, "after one %.2f%%, after eight %.2f%%", first * 100, error * 100);
        CHECK(fabsf(m.scale - far.scale) < .004f, "scale %.3f, not %.3f", m.scale, far.scale);
        double kept[ALIGN_KEPT]; AlignModel again = ALIGN_NEW;
        align_kept(&m, kept);
        CHECK(align_again(&again, kept) && !memcmp(&m, &again, sizeof m), "kept");
        for (int i = 0; i < ALIGN_KEPT; i++) for (int k = 0; k < 2; k++) { double wrong[ALIGN_KEPT]; memcpy(wrong, kept, sizeof kept); wrong[i] = k ? NAN : 1e9; CHECK(!align_again(&again, wrong), "%d taken", i); }
        /* Another camera module: after three it starts anew. */
        for (int n = 0; n < 4; n++) align_learn(&m, (AlignPlace){ 2.1f, 0, far.right + .1f, far.down }, 420);
        CHECK(fabsf(align_expect(&m, 420).right - far.right - .1f) < .01f, "stays with the old one");
    }
}
static void view_tests(void) {
    const AlignPlace p = { 2.1f, 0, .06f, -.05f };
    PictureView v = align_view(p, 1, MW, TW);
    CHECK(v.zoom == 1 && !v.right && !v.down, "1x is not as it was");
    v = align_view(p, 1.3f, MW, TW); CHECK(v.zoom == 1 && !v.right && !v.down, "1.3x");
    v = align_view(p, 1.9f, MW, TW);
    /* Half as wide as what is delivered is as wide as the tele picture. */
    CHECK(fabsf((MW - 1) / v.zoom / 2 - (TW - 1) / p.scale) < .01f && fabsf(v.right - .06f * MW) < .01f && fabsf(v.down + .05f * MW) < .01f, "%f %f %f", v.zoom, v.right, v.down);
    float before = 0;
    for (float z = 1.2f; z < 2; z += .01f) {
        v = align_view(p, z, MW, TW);
        CHECK(v.right >= before && v.right - before < 4, "a jump at %.2f: %.2f to %.2f", z, before, v.right); before = v.right;
        const float half = (MW - 1) / v.zoom / z / 2;
        CHECK(MW / 2.f + v.right + half < MW && MW / 2.f + v.right - half > 0 && fabsf(v.down) + half * .75f < H / 2.f, "beyond the edge at %.2f", z);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) { model_tests(), view_tests(); printf("camera align: what is learned: %s\n", bad ? "FAILED" : "ok"); return bad != 0; }
    /* A part of the scenes for each process. */
    const int which = atoi(argv[1]), all = atoi(argv[2]);
    static const struct { const char *name; float light, grain; int blur; float most; } ways[] = {
        { "bright", 160, 1, 0, .004f }, { "dim", 40, 3, 0, .006f }, { "dark", 12, 5, 0, .012f }, { "out of focus", 120, 1, 60, .012f } };
    float worst[4] = { 0 }, least = 1, rival = -1;
    int found = 0, asked = 0;
    for (int n = which; n < 24; n += all) {
        seed = (uint32_t)n * 7919 + 1; for (int i = 0; i < 9; i++) chance();
        const AlignPlace p = { 2 + .2f * chance(), .06f * (chance() - .5f), .12f * (chance() - .5f), .12f * (chance() - .5f) };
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
            const AlignMatch o = pair(q, NearThing, NearThing, 120, 1, 0, 50);
            CHECK(o.good && fabsf(o.place.right - (q.right - 50.f / MW)) < .004f && fabsf(o.place.down - q.down) < .004f, "near: %.3f %.3f x%.3f, like %.2f rival %.2f", o.place.right, o.place.down, o.place.scale, o.like, o.rival);
        }
    }
    printf("camera align %d: %s, %d of %d found, off by %.2f %.2f %.2f %.2f%% (bright, dim, dark, out of focus), like >= %.2f, rival <= %.2f\n", which, bad ? "FAILED" : "ok", found, asked, worst[0] * 100, worst[1] * 100, worst[2] * 100, worst[3] * 100, least, rival);
    return bad != 0;
}
