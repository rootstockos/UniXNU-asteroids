/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraTint.h and the white balance of CameraPicture.h: two cameras with colours of their own look at a made-up place, the near one at its middle half. */
#include <stdio.h>
#include <time.h>
#include "../../hal/CameraTint.h"
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { W = 2048, H = 1536, S = W / 4 * 5 };
static uint32_t seed = 1;
static float chance(void) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (float)(seed >> 8) / 16777216.f; }
static float lattice(int x, int y, uint32_t k) { uint32_t n = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + k * 2246822519u; n = (n ^ n >> 13) * 1274126177u; return (float)((n ^ n >> 16) & 65535) / 65535; }
static float smooth(float x, float y, float size, uint32_t k) {
    const float u = x / size + 1000, v = y / size + 1000; const int i = (int)u, j = (int)v; const float a = u - (float)i, b = v - (float)j;
    return (lattice(i, j, k) * (1 - a) + lattice(i + 1, j, k) * a) * (1 - b) + (lattice(i, j + 1, k) * (1 - a) + lattice(i + 1, j + 1, k) * a) * b;
}
/* cast: what the sensor makes of red and blue; zoom, right: where it looks; grain: in steps; kind: another place; thing: something that only this one sees. */
typedef struct { float red, blue, zoom, right, light, grain; uint32_t kind; bool thing; } Shot;
static uint8_t raw[S * H];
static PictureSource shot(Shot s) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        const float u = ((float)(x & ~7) - W / 2) / s.zoom + s.right, v = ((float)(y & ~7) - H / 2) / s.zoom;
        float c[3] = { .15f + .9f * smooth(u, v, 300, s.kind), .2f + .8f * smooth(u, v, 200, s.kind + 1), .1f + .9f * smooth(u, v, 350, s.kind + 2) };
        if (s.kind >= 100) c[0] = c[1] = c[2] = .5f;
        if (s.thing && fabsf(u) < 110 && fabsf(v) < 80) c[0] = 1, c[1] = c[2] = .1f;
        const int which = (y & 1) + (x & 1);
        const float to = c[which] * (which == 0 ? s.red : which == 2 ? s.blue : 1) * s.light + s.grain * (chance() + chance() - 1) * 2;
        const int n = picture_clip(PICTURE_BLACK + (int)(to + .5f), 1023);
        uint8_t *p = raw + y * S + x / 4 * 5;
        if (!(x & 3)) p[4] = 0;
        p[x & 3] = (uint8_t)(n >> 2), p[4] = (uint8_t)(p[4] | (n & 3) << 2 * (x & 3));
    }
    return (PictureSource){ raw, W, H, S, NULL };
}
static Tint tint(Shot s) { static Tint t; const PictureSource in = shot(s); tint_look(&in, &t); return t; }

int main(void) {
    /* The comparison finds what the gains differ by, whatever the brightness, and to some degree where the near one looks. */
    static const struct { float zoom, right, light, grain; bool thing; } cases[] = { { 2, 0, 500, 0, false }, { 1.95f, 60, 500, 4, false }, { 1.9f, -110, 250, 10, false }, { 2.1f, 90, 120, 14, false }, { 1.97f, 40, 400, 5, true } };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const Tint wide = tint((Shot){ .6f, .5f, 1, 0, 450, 5, 1, false }), near = tint((Shot){ .66f, .57f, cases[i].zoom, cases[i].right, cases[i].light, cases[i].grain, 1, cases[i].thing });
        const clock_t from = clock();
        const TintMatch m = tint_compare(&wide, &near);
        const double took = (double)(clock() - from) * 1000 / CLOCKS_PER_SEC;
        /* A thing that only one of them sees: not found, or found right. */
        CHECK((cases[i].thing && !m.good) || (m.good && fabsf(m.shift.red - logf(.6f / .66f)) < .025f && fabsf(m.shift.blue - logf(.5f / .57f)) < .025f && fabsf(m.shift.light - logf(450 / cases[i].light)) < .03f), "case %u: like %.2f, %.3f %.3f, not %.3f %.3f, %.1f ms", i, m.like, m.shift.red, m.shift.blue, logf(.6f / .66f), logf(.5f / .57f), took);
    }
    /* Another place, a wall and the dark say nothing. */
    const Tint wide = tint((Shot){ .6f, .5f, 1, 0, 450, 5, 1, false });
    for (uint32_t k = 10; k < 40; k += 3) { const Tint other = tint((Shot){ .9f, .3f, 2, 0, 450, 5, k, false }); const TintMatch m = tint_compare(&wide, &other); CHECK(!m.good, "place %u: like %.2f", k, m.like); }
    const Tint wall = tint((Shot){ .6f, .5f, 1, 0, 450, 5, 100, false }), beside = tint((Shot){ .66f, .57f, 2, 0, 450, 5, 100, false }), dark = tint((Shot){ .66f, .57f, 2, 0, 12, 5, 1, false });
    CHECK(!tint_compare(&wall, &beside).good, "a wall"); CHECK(!tint_compare(&wide, &dark).good, "the dark");
    /* From one to the other in a known light, and between two; there and back is nothing; without the numbers too. */
    const TintWhite a = { 3, { .5f, .6f, .9f }, { .75f, .6f, .4f } }, b = { 3, { .55f, .68f, .95f }, { .82f, .66f, .47f } }, none = { .count = 0 };
    for (int i = 0; i < 3; i++) {
        const TintShift s = tint_between(&a, &b, 256 / a.red[i], 256 / a.blue[i]), back = tint_between(&b, &a, 256 / b.red[i], 256 / b.blue[i]);
        CHECK(fabsf(s.red - logf(a.red[i] / b.red[i])) < .006f && fabsf(s.blue - logf(a.blue[i] / b.blue[i])) < .006f && fabsf(s.red + back.red) < .012f && fabsf(s.blue + back.blue) < .012f, "light %d: %.3f %.3f", i, s.red, s.blue);
    }
    const TintShift half = tint_between(&a, &b, 256 / .73f, 256 / .49f), zero = tint_between(&a, &none, 400, 400);
    CHECK(half.red < 0 && half.red > logf(.6f / .68f) && half.blue < 0 && !zero.red && !zero.blue, "between %.3f %.3f", half.red, half.blue);
    /* What is learned: the mean of what was seen, not what is wild; three wild ones in a row are the truth. */
    TintModel m = { .seen = 0 };
    CHECK(!tint_learn(&m, (TintShift){ .5f, 0, 0 }) && !tint_learn(&m, (TintShift){ NAN, 0, 0 }) && !m.seen, "nonsense");
    for (int i = 0; i < 20; i++) CHECK(tint_learn(&m, (TintShift){ .05f + .02f * (chance() - .5f), -.04f, i % 5 ? .3f : 3 }), "%d", i);
    CHECK(fabsf(m.rest.red - .05f) < .008f && fabsf(m.rest.blue + .04f) < .001f && fabsf(m.rest.light - .3f) < .02f, "%.3f %.3f %.3f", m.rest.red, m.rest.blue, m.rest.light);
    const TintShift wild = { .25f, .2f, 0 };
    CHECK(!tint_learn(&m, wild) && !tint_learn(&m, wild) && fabsf(m.rest.red - .05f) < .008f && tint_learn(&m, wild) && m.rest.red == .25f && m.seen == 1, "wild %.3f", m.rest.red);
    TintModel again; const double kept[] = { 7, .1, -.1, .4 }, broken[][4] = { { 0, 0, 0, 0 }, { 3, NAN, 0, 0 }, { 3, 0, 1, 0 }, { 2000, 0, 0, 0 }, { 3, 0, 0, 2 } };
    CHECK(tint_again(&again, kept) && again.seen == 7 && again.rest.red == .1f && again.rest.light == .4f, "kept"); for (int i = 0; i < 5; i++) CHECK(!tint_again(&again, broken[i]), "broken %d", i);
    /* The balance: right at the first picture; what another camera hands over stays, though the average here is something else, follows the light, and in the end
     * the average counts again. */
    PictureLook look = PICTURE_LOOK_FIRST;
    PictureSource in = shot((Shot){ .8f, .4f, 1, 0, 450, 5, 100, false });
    picture_judge(&in, 0, &look, NULL); CHECK(fabsf(look.red - 320) < 8 && fabsf(look.blue - 640) < 16, "at once %.0f %.0f", look.red, look.blue);
    look.red = 380, look.blue = 560, look.judged = 8, look.held = true;
    for (int i = 0; i < 10; i++) picture_judge(&in, 0, &look, NULL);
    CHECK(fabsf(look.red - 380) < 4 && fabsf(look.blue - 560) < 6, "handed over %.0f %.0f", look.red, look.blue);
    in = shot((Shot){ .8f * .8f, .4f * 1.25f, 1, 0, 450, 5, 100, false });
    for (int i = 0; i < 40; i++) picture_judge(&in, 0, &look, NULL);
    CHECK(fabsf(look.red - 380 / .8f) < 25 && fabsf(look.blue - 560 / 1.25f) < 25, "another light %.0f %.0f", look.red, look.blue);
    for (int i = 0; i < 1500; i++) picture_judge(&in, 0, &look, NULL);
    CHECK(fabsf(look.red - 400) < 10 && fabsf(look.blue - 512) < 13, "in the end %.0f %.0f", look.red, look.blue);
    printf("camera tint: %s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
