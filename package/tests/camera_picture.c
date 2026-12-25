/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraPicture.h on the Mac: colours, ranges, edges and the exposure loop, with a sensor that is made up here. */
#include "../../hal/CameraPicture.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { W = 1600, H = 1200, S = 2000 };
static uint8_t raw[S * H];
static void put(uint32_t x, uint32_t y, int v) {
    v = v < 0 ? 0 : v > 1023 ? 1023 : v;
    uint8_t *p = raw + y * S + x / 4 * 5; unsigned s = 2 * (x & 3);
    p[x & 3] = (uint8_t)(v >> 2), p[4] = (uint8_t)((p[4] & ~(3u << s)) | (unsigned)(v & 3) << s);
}
/* A scene in linear light: left half one colour, right half another. */
static void scene(double exposure, const double a[3], const double b[3]) {
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        const double *c = x < W / 2 ? a : b;
        put(x, y, 64 + (int)(exposure * c[(y & 1) + (x & 1)]));
    }
}
static PictureTarget target(uint32_t format, uint32_t w, uint32_t h) {
    PictureTarget t = { format, w, h, false, { 0, 0 }, { 0, 0 } };
    size_t bytes = format == PICTURE_BGRA ? 4 : format == PICTURE_X420 || format == PICTURE_XF20 ? 2 : 1;
    t.stride[0] = t.stride[1] = w * bytes;
    /* Exactly as large as needed, so that a write past the end is caught. */
    t.plane[0] = malloc(t.stride[0] * h), t.plane[1] = malloc(t.stride[1] * ((h + 1) / 2));
    return t;
}
static void done(PictureTarget *t) { free(t->plane[0]); free(t->plane[1]); }
int main(void) {
    uint16_t curve[1024]; picture_curve(curve);
    CHECK(curve[0] == 0 && curve[1023] == 1023, "%d %d", curve[0], curve[1023]);
    for (int i = 1; i < 1024; i++) CHECK(curve[i] >= curve[i - 1], "%d", i);
    PictureSource in = { raw, W, H, S, NULL };
    /* A grey that the sensor sees with less red and blue; the gains bring it back. */
    const double grey[3] = { .5, 1, .625 }, red[3] = { .9, .3, .1 };
    PictureLook look = { 512, 410, 0 };
    scene(200, grey, grey);
    static const uint32_t formats[] = { PICTURE_420F, PICTURE_420V, PICTURE_X420, PICTURE_XF20, PICTURE_BGRA };
    static const uint32_t sizes[][2] = { { 1440, 1080 }, { 1920, 1080 }, { 4224, 3024 }, { 160, 120 }, { 1080, 1440 }, { 642, 362 }, { 4896, 4896 } };
    for (unsigned f = 0; f < 5; f++) for (unsigned s = 0; s < 7; s++) for (int m = 0; m < 2; m++) {
        PictureTarget t = target(formats[f], sizes[s][0], sizes[s][1]);
        t.matrix709 = m;
        picture_rows(&in, &look, 256, curve, &t, 0, t.height / 2 & ~1u);
        picture_rows(&in, &look, 256, curve, &t, t.height / 2 & ~1u, t.height);
        uint32_t level = curve[(200 * 273) >> 8];
        for (uint32_t k = 0; k < 40; k++) {
            uint32_t x = (k * 7919) % t.width & ~1u, y = (k * 104729) % t.height & ~1u;
            if (k == 38) x = (t.width - 2) & ~1u, y = (t.height - 2) & ~1u;
            if (k == 39) x = y = 0;
            const uint8_t *p = t.plane[0] + y * t.stride[0], *q = t.plane[1] + y / 2 * t.stride[1];
            if (formats[f] == PICTURE_BGRA) { for (int c = 0; c < 3; c++) CHECK(abs(p[4 * x + (unsigned)c] - (int)level / 4) <= 2, "%d %u", p[4 * x + (unsigned)c], level / 4); CHECK(p[4 * x + 3] == 255, "alpha"); continue; }
            bool ten = formats[f] == PICTURE_X420 || formats[f] == PICTURE_XF20, video = formats[f] == PICTURE_420V || formats[f] == PICTURE_X420;
            int l = ten ? ((const uint16_t *)(const void *)p)[x] >> 6 : p[x] << 2, want = video ? 64 + (int)level * 876 / 1023 : (int)level;
            int u = ten ? ((const uint16_t *)(const void *)q)[x] >> 6 : q[x] << 2, v = ten ? ((const uint16_t *)(const void *)q)[x + 1] >> 6 : q[x + 1] << 2;
            CHECK(abs(l - want) <= 6, "format %u: luma %d, wanted %d", f, l, want);
            CHECK(abs(u - 512) <= 10 && abs(v - 512) <= 10, "format %u: chroma %d %d", f, u, v);
        }
        done(&t);
    }
    /* Colour: red on the right, the sides not exchanged; blue and red not exchanged in BGRA and in the chroma. */
    scene(400, grey, red);
    PictureTarget t = target(PICTURE_BGRA, 800, 600);
    picture_rows(&in, &look, 256, curve, &t, 0, 600);
    const uint8_t *p = t.plane[0] + 300 * t.stride[0] + 4 * 600; CHECK(p[2] > 200 && p[0] < 80 && p[1] < 140, "red is %d %d %d", p[2], p[1], p[0]);
    p = t.plane[0] + 300 * t.stride[0] + 4 * 200; CHECK(abs(p[2] - p[0]) < 6, "grey is %d %d %d", p[2], p[1], p[0]);
    done(&t);
    t = target(PICTURE_420F, 800, 600); picture_rows(&in, &look, 256, curve, &t, 0, 600);
    p = t.plane[1] + 150 * t.stride[1] + 600; CHECK(p[1] > 170 && p[0] < 120, "red's chroma %d %d", p[0], p[1]); done(&t);
    t = target(PICTURE_420F, 800, 600); picture_rows(&in, &look, 1024, curve, &t, 0, 600); done(&t);
    for (unsigned f = 0; f < 5; f++) { t = target(formats[f], 642, 362); picture_plain(&t); done(&t); }
    /* Highlights stay neutral. */
    scene(5000, grey, grey); t = target(PICTURE_BGRA, 800, 600); picture_rows(&in, &look, 256, curve, &t, 0, 600);
    p = t.plane[0] + 4 * 100; CHECK(p[0] > 250 && p[1] > 250 && p[2] > 250, "white is %d %d %d", p[2], p[1], p[0]); done(&t);
    /* The exposure loop, with the driver's two frames of delay, from too bright and too dark, in bright, ordinary and dark places. */
    static const double places[] = { 3.0, .02, .0012, 1e-6 };
    for (unsigned s = 0; s < 4; s++) for (int start = 0; start < 2; start++) {
        look = PICTURE_LOOK_FIRST;
        uint64_t pipe[3]; pipe[0] = pipe[1] = pipe[2] = start ? PICTURE_EXPOSURE_MAX : PICTURE_EXPOSURE_MIN;
        uint32_t mean = 0, last = 0; int turns = 0;
        for (int n = 0; n < 60; n++) {
            scene((double)pipe[0] * places[s], grey, grey);
            picture_judge(&in, pipe[0], &look, &mean);
            pipe[0] = pipe[1], pipe[1] = pipe[2], pipe[2] = look.exposure;
            if (n > 40 && mean != last && last) turns++;
            last = mean;
        }
        bool limit = look.exposure == PICTURE_EXPOSURE_MAX || look.exposure == PICTURE_EXPOSURE_MIN;
        CHECK((mean > 80 && mean < 180) || limit, "place %u: mean %u, exposure %llu", s, mean, (unsigned long long)look.exposure);
        CHECK(turns < 4, "place %u swings: %d", s, turns);
        if (s < 3 && !limit) CHECK(abs((int)look.red - 512) < 40 && abs((int)look.blue - 410) < 40, "balance %u %u", look.red, look.blue);
    }
    /* Grain: a still scene gets calm, brightness does not shift, what moves does not drag, a new exposure does not start it again. */
    static uint16_t calm[W * H]; uint16_t grain[64];
    uint64_t exposure = 5214ull * 16 * 5; picture_grain(exposure, grain);
    srand(1);
    double before = 0, after = 0, shift = 0;
    for (uint32_t n = 0; n < 24; n++) {
        bool moved = n >= 16, brighter = n >= 20;
        double scale = brighter ? 1.5 : 1;
        for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
            double v = (x < W / 2 + (moved ? 200 : 0) ? 140 : 400) * scale, u = 0;
            for (int k = 0; k < 6; k++) u += (double)rand() / RAND_MAX - .5;
            put(x, y, 64 + (int)lround(v + u * 1.414 * sqrt(.21 * 5 * v + 5)));
        }
        picture_calm(&in, calm, grain, n, n == 20 ? 384 : 256, 0, H / 2), picture_calm(&in, calm, grain, n, n == 20 ? 384 : 256, H / 2, H);
        double raws = 0, calms = 0, mean = 0;
        for (uint32_t y = 100; y < 300; y++) for (uint32_t x = 100; x < 300; x++) {
            const uint8_t *q = raw + y * S + x / 4 * 5; double r = (q[x & 3] << 2 | (q[4] >> 2 * (x & 3) & 3)) - 64 - 140 * scale, c = calm[y * W + x] / 16. - 64 - 140 * scale;
            raws += r * r, calms += c * c, mean += c;
        }
        raws = sqrt(raws / 40000), calms = sqrt(calms / 40000), mean /= 40000;
        if (n == 15) before = raws, after = calms, shift = mean;
        if (n == 21) CHECK(calms < raws * .55, "after a new exposure: %.1f of %.1f", calms, raws);
        if (n == 16) {
            double drag = 0;
            for (uint32_t y = 100; y < 300; y++) for (uint32_t x = W / 2 + 8; x < W / 2 + 192; x++) drag += calm[y * W + x] / 16. - 64 - 140;
            CHECK(fabs(drag / 200 / 184) < 4, "what moved is still there: %.1f", drag / 200 / 184);
        }
    }
    CHECK(after < before * .4 && fabs(shift) < 1.5, "grain %.1f, then %.1f, shifted by %.2f", before, after, shift);
    in.calm = calm;
    t = target(PICTURE_420F, 4032, 3024); picture_rows(&in, &look, 256, curve, &t, 0, 3024); done(&t);
    clock_t calming = clock(); for (int n = 0; n < 10; n++) picture_calm(&in, calm, grain, 9, 256, 0, H);
    double calm_ms = (double)(clock() - calming) * 100 / CLOCKS_PER_SEC;
    t = target(PICTURE_420F, 4032, 3024); clock_t large = clock(); for (int n = 0; n < 5; n++) picture_rows(&in, &look, 256, curve, &t, 0, 3024);
    printf("grain %.1f -> %.1f in %.1f ms; %.1f ms for 4032x3024\n", before, after, calm_ms, (double)(clock() - large) * 200 / CLOCKS_PER_SEC); done(&t);
    in.calm = NULL;
    scene(200, grey, grey); t = target(PICTURE_420F, 1440, 1080);
    clock_t from = clock(); for (int n = 0; n < 10; n++) picture_rows(&in, &look, 256, curve, &t, 0, 1080);
    printf("camera picture: %s, %.1f ms for 1440x1080\n", bad ? "FAILED" : "ok", (double)(clock() - from) * 100 / CLOCKS_PER_SEC); done(&t);
    return bad != 0;
}
