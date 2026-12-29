/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraPicture.h on the Mac: colours, ranges, edges and the exposure loop, with a sensor that is made up here. */
#include "../../hal/CameraPicture.h"
#include "camera_processor.h"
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
/* --- grain and movement --- */
/* A place to look at, larger than the picture: soft and sharp shapes of many sizes, some with little contrast. In sixteenths above black. */
enum { PW = 2400, PH = 1800 };
static float place[PW * PH];
static uint32_t seed = 1;
static float chance(void) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (float)(seed >> 8) / 16777216.f; }
static void place_make(float light) {
    for (int i = 0; i < PW * PH; i++) place[i] = light;
    for (int n = 0; n < 900; n++) {
        int size = 6 + (int)(chance() * chance() * 260), cx = (int)(chance() * PW), cy = (int)(chance() * PH), round_ = n & 1;
        float by = 1 + (chance() - .5f) * (n % 3 ? .35f : 1.3f);
        for (int y = cy - size < 0 ? 0 : cy - size; y < cy + size && y < PH; y++) for (int x = cx - size < 0 ? 0 : cx - size; x < cx + size && x < PW; x++)
            if (!round_ || (x - cx) * (x - cx) + (y - cy) * (y - cy) < size * size) place[y * PW + x] *= by;
    }
    for (int i = 0; i < PW * PH; i++) place[i] = fminf(fmaxf(place[i], light * .15f), light * 5);
}
static float normal[65536];
/* The frame seen from x, y (turned a little by `turn` a row), with the grain of `gain`, which is `more` times what CameraPicture.h thinks. */
static void see(float x0, float y0, float turn, float gain, float more, float scale) {
    uint32_t at = (uint32_t)(chance() * 65535);
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        float px = x0 + (float)x + turn * (float)y, py = y0 + (float)y - turn * (float)x;
        int ix = (int)px, iy = (int)py; float fx = px - (float)ix, fy = py - (float)iy;
        const float *p = place + iy * PW + ix;
        float v = ((p[0] * (1 - fx) + p[1] * fx) * (1 - fy) + (p[PW] * (1 - fx) + p[PW + 1] * fx) * fy) * scale;
        at = at * 1664525u + 1013904223u;
        put(x, y, 64 + (int)lroundf(v + normal[at >> 16] * more * sqrtf(.21f * gain * v + .2f * gain * gain + .3f)));
    }
}
/* How far the average is from the place without grain (rms), and how much of the difference to where the camera was before is still in it. */
static void compare(const uint16_t *calm, float x0, float y0, float turn, float bx, float by, float before, float scale, double *off, double *ghost) {
    double sum = 0, a = 0, b = 0; uint32_t n = 0;
    for (uint32_t y = 200; y < H - 200; y += 3) for (uint32_t x = 200; x < W - 200; x += 3) {
        float px = x0 + (float)x + turn * (float)y, py = y0 + (float)y - turn * (float)x;
        float v = place[(int)(py + .5f) * PW + (int)(px + .5f)] * scale, w = place[(int)(by + (float)y - before * (float)x + .5f) * PW + (int)(bx + (float)x + before * (float)y + .5f)] * scale;
        double c = calm[y * W + x] / 16. - 64 - v; sum += c * c, n++;
        a += c * (w - v), b += (double)(w - v) * (w - v);
    }
    *off = sqrt(sum / n), *ghost = b > 0 ? a / b : 0;
}
typedef struct { PictureCalm at[2]; PictureSmall small[2]; uint32_t now, frames; float by; PictureStep step; PictureTally tally; } Average;
static Average average_new(void) {
    Average a = { .by = 1 };
    for (int i = 0; i < 2; i++) {
        a.at[i] = (PictureCalm){ malloc(W * H * 2), malloc(W * H / 64) };
        picture_small_at(&a.small[i], malloc(picture_small_values(W, H) * 2), W, H);
    }
    return a;
}
static void average_free(Average *a) { for (int i = 0; i < 2; i++) free(a->at[i].calm), free(a->at[i].grain), free(a->small[i].cells[0]); }
/* As calm_frame() of hal/CameraPlugIn.m. */
static const uint16_t *average(Average *a, const PictureSource *in, uint64_t exposure, uint32_t scale) {
    a->now ^= 1; uint32_t n = a->now;
    a->step = (PictureStep){ .scale = scale, .first = !a->frames++ };
    picture_small_rows(in, &a->small[n], 0, H / 8), picture_small_rows(in, &a->small[n], H / 8, H / 4), picture_small_rest(&a->small[n]);
    if (!a->step.first) picture_moved(&a->small[n], &a->small[n ^ 1], scale, a->step.moved);
    picture_grain(exposure, a->by, a->step.grain);
    memset(&a->tally, 0, sizeof(a->tally));
    picture_calm(in, &a->at[n ^ 1], &a->at[n], &a->step, 0, 600, &a->tally), picture_calm(in, &a->at[n ^ 1], &a->at[n], &a->step, 600, H, &a->tally);
    if (!a->step.first) a->by = picture_grain_seen(a->by, &a->tally, !a->step.moved[0] && !a->step.moved[1]);
    return a->at[n].calm;
}
static void grain_tests(PictureSource *in, const PictureLook *look, const uint16_t curve[1024]) {
    for (int i = 0; i < 65536; i++) normal[i] = sqrtf(-2 * logf(chance() + 1e-7f)) * cosf(6.2831853f * chance());
    /* light, gain, grain that is more or less than expected */
    static const float cases[][3] = { { 90, 16, 1 }, { 90, 16, 1.4f }, { 90, 16, .6f }, { 150, 2, 1 }, { 25, 16, 1 } };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(*cases); c++) {
        float light = cases[c][0], gain = cases[c][1], more = cases[c][2];
        uint64_t exposure = (uint64_t)(5214 * 16 * gain);
        place_make(light);
        Average a = average_new();
        double raws = more * sqrt(.21 * gain * light + .2 * gain * gain + .3), off = 0, ghost = 0, rest, pan, step, turned, worst = 0;
        float x = 300, y = 200, px = x, py = y;
        const uint16_t *out = NULL;
        for (int n = 0; n < 40; n++) see(x, y, 0, gain, more, 1), out = average(&a, in, exposure, 256);
        compare(out, x, y, 0, x + 9, y, 0, 1, &rest, &ghost);
        CHECK(!a.step.moved[0] && !a.step.moved[1], "case %u: still, but moved %d %d", c, a.step.moved[0], a.step.moved[1]);
        CHECK(rest < raws * .42, "case %u: still, %.1f of %.1f (grain x%.2f)", c, rest, raws, a.by);
        CHECK(fabsf(a.by / more - 1) < .15f, "case %u: grain x%.2f, not x%.2f", c, a.by, more);
        /* The camera turns slowly, then faster. */
        pan = 0;
        for (int n = 0; n < 24; n++) {
            float vx = n < 12 ? 3.3f : 21.7f, vy = n < 12 ? 1.6f : -5.2f;
            px = x, py = y, x += vx, y += vy;
            see(x, y, 0, gain, more, 1), out = average(&a, in, exposure, 256);
            /* The picture moves the other way. */
            if (n && n != 12) CHECK(fabsf((float)a.step.moved[0] + vx) < 2.6f && fabsf((float)a.step.moved[1] + vy) < 2.6f, "case %u frame %d: moved %d %d, not %.1f %.1f", c, n, a.step.moved[0], a.step.moved[1], -vx, -vy);
            compare(out, x, y, 0, px - 2 * vx, py - 2 * vy, 0, 1, &off, &ghost);
            if (fabs(ghost) > worst) worst = fabs(ghost);
            if (off > pan) pan = off;
        }
        CHECK(worst < .08, "case %u: %.2f of the place before is still there", c, worst);
        CHECK(pan < raws * .95 + light * .03, "case %u: moving, %.1f of %.1f", c, pan, raws);
        /* A jump that is too far to follow: one new picture. */
        px = x, py = y, x = 60, y = 500; see(x, y, 0, gain, more, 1), out = average(&a, in, exposure, 256);
        compare(out, x, y, 0, px, py, 0, 1, &step, &ghost);
        CHECK(fabs(ghost) < .08, "case %u: %.2f after a jump", c, ghost);
        for (int n = 0; n < 6; n++) see(x, y, 0, gain, more, 1), out = average(&a, in, exposure, 256);
        compare(out, x, y, 0, px, py, 0, 1, &off, &ghost);
        CHECK(off < raws * .55 && fabs(ghost) < .03, "case %u: six frames after a jump %.1f of %.1f, %.2f", c, off, raws, ghost);
        /* Turning about the middle, which no shift describes; a new exposure on the way. */
        worst = 0;
        for (int n = 1; n < 9; n++) {
            float scale = n > 4 ? 1.5f : 1;
            see(x, y + 20, (float)n * .004f, gain, more, scale), out = average(&a, in, exposure, n == 5 ? 384 : 256);
            compare(out, x, y + 20, (float)n * .004f, x, y + 20, (float)(n - 2) * .004f, scale, &turned, &ghost);
            if (fabs(ghost) > worst) worst = fabs(ghost);
        }
        CHECK(worst < .1, "case %u: turning, %.2f", c, worst);
        printf("grain %.1f: still %.1f, moving %.1f, turning %.1f; x%.2f\n", raws, rest, pan, turned, a.by);
        average_free(&a);
    }
    /* Something moves by itself in front of a still camera. */
    {
        place_make(90);
        Average a = average_new(); const uint16_t *out = NULL; double worst = 0;
        for (int n = 0; n < 30; n++) {
            see(300, 200, 0, 16, 1, 1);
            int left = n < 20 ? 400 : 400 + (n - 19) * 14;
            for (int y = 500; y < 700; y++) for (int x = left; x < left + 200; x++) put((uint32_t)x, (uint32_t)y, 64 + (int)lroundf(150 + normal[(uint32_t)(y * 211 + x * 7 + n * 997) & 65535] * 23));
            out = average(&a, in, 5214 * 16 * 16, 256);
            if (n < 21) continue;
            double drag = 0, want = 0; int count = 0;
            for (int y = 520; y < 680; y++) for (int x = left - 26; x < left - 16; x++) drag += out[y * W + x] / 16. - 64, want += place[(200 + y) * PW + 300 + x], count++;
            if (fabs(drag - want) / count > worst) worst = fabs(drag - want) / count;
        }
        CHECK(worst < 8, "what moved leaves %.1f behind", worst);
        average_free(&a);
    }
    PictureTarget t = target(PICTURE_420F, 4032, 3024);
    Average a = average_new(); see(300, 200, 0, 16, 1, 1); in->calm = average(&a, in, 5214 * 16 * 16, 256); see(306, 204, 0, 16, 1, 1);
    clock_t from = clock(); for (int n = 0; n < 10; n++) in->calm = average(&a, in, 5214 * 16 * 16, 256);
    double each = (double)(clock() - from) * 100 / CLOCKS_PER_SEC;
    from = clock(); for (int n = 0; n < 5; n++) picture_rows(in, look, PICTURE_ALL, curve, &t, 0, 3024);
    printf("average %.1f ms, 4032x3024 %.1f ms\n", each, (double)(clock() - from) * 200 / CLOCKS_PER_SEC);
    done(&t); in->calm = NULL; average_free(&a);
}
/* The larger sensors: any of the three orders, upside down or not, any filling of the lines, against the plain way to do it. */
static unsigned large_value(uint32_t x, uint32_t y) { return (x * 2654435761u ^ (y + 1) * 40503u ^ (x * y) >> 3) >> 7 & 1023; }
static void large_tests(void) {
    enum { LW = 3280, LH = 64, ROOM = 4112 * (LH + 2) };
    static uint8_t large[ROOM], half[LW * LH / 2];
    static uint16_t line[LW], plain[LW];
    for (uint32_t w = LW; w >= 4; w -= 364) {        /* the fast way to unpack, and the plain one */
        for (uint32_t i = 0; i < LW; i++) large[i] = (uint8_t)(i * 37 + i / 7);
        picture_unpack(large, line, w & ~3u);
        for (uint32_t x = 0; x < (w & ~3u); x++) plain[x] = (uint16_t)(large[x / 4 * 5 + x % 4] << 2 | (large[x / 4 * 5 + 4] >> (x % 4 * 2) & 3));
        CHECK(!memcmp(line, plain, (w & ~3u) * 2), "unpack %u", w);
        if (w < 364) break;
    }
    for (uint32_t order = 0; order < 3; order++) for (int turned = 0; turned < 2; turned++) {
        const uint32_t stride = LW / 4 * 5 + 12;
        for (uint32_t y = 0; y < LH; y++) for (uint32_t x = 0; x < LW; x++) {
            uint8_t *p = large + y * stride + x / 4 * 5; unsigned v = large_value(x, y);
            p[x % 4] = (uint8_t)(v >> 2); if (!(x % 4)) p[4] = 0;
            p[4] |= (uint8_t)((v & 3) << x % 4 * 2);
        }
        PictureLarge in = { large, LW, LH, stride, order, turned };
        for (uint32_t y = 0; y < LH / 2; y += 2) {
            picture_halve(&in, half, y, y + 2);
            for (uint32_t i = 0; i < 2; i++) {
                picture_unpack(half + (y + i) * picture_half_line(LW), line, LW / 2);
                int off = 0;
                for (uint32_t x = 0; x < LW / 2; x++) {
                    /* Where this colour is in a 4x4 tile: red, green beside red, green below red, blue. */
                    uint32_t tx = turned ? LW / 4 - 1 - x / 2 : x / 2, ty = turned ? LH / 4 - 1 - y / 2 : y / 2, cx = (x & 1) ^ (order == 1), cy = i ^ (order == 2), sum = 2;
                    for (uint32_t k = 0; k < 4; k++) sum += large_value(4 * tx + cx + 2 * (k & 1), 4 * ty + cy + 2 * (k >> 1));
                    off += line[x] != sum >> 2;
                }
                CHECK(!off, "order %u, turned %d, row %u: %d values", order, turned, y + i, off);
            }
        }
    }
    /* How long the lines are, for a dark, even scene with little grain; and nothing is said about a white one. */
    enum { FW = 4080, FH = 3072 };
    static const uint32_t shapes[3][2] = { { 4080, 3072 }, { 3280, 2464 }, { 4096, 3072 } };
    uint8_t *frame = malloc(5120 * FH + 64);
    for (int s = 0; s < 3; s++) for (uint32_t fill = 1; fill <= 16; fill *= 4) for (int white = 0; white < 2; white++) {
        if (fill == 4) fill = 8;
        uint32_t tight = shapes[s][0] / 4 * 5, stride = (tight + fill - 1) / fill * fill;
        memset(frame, 0xff, 5120 * FH + 64);
        srand(7);
        if (!white) for (uint32_t y = 0; y < shapes[s][1]; y++) for (uint32_t x = 0; x < tight; x++) frame[y * stride + x] = x % 5 == 4 ? (uint8_t)(rand() >> 8) : (uint8_t)(17 + (rand() >> 9 & 1));
        uint32_t got = picture_stride(frame, shapes[s][0], shapes[s][1]);
        CHECK(white ? !got || got == tight : got == stride, "%u wide, filled up to %u: %u and not %u", shapes[s][0], fill, got, stride);
        if (fill == 8) fill = 4;
    }
    clock_t from = clock();
    uint8_t *small = malloc(FW / 8 * 5 * FH / 2);
    PictureLarge in = { frame, FW, FH, 5104, 1, true };
    for (int i = 0; i < 5; i++) picture_halve(&in, small, 0, FH / 2);
    printf("camera picture: half size in %.1f ms\n", (double)(clock() - from) * 200 / CLOCKS_PER_SEC);
    free(small), free(frame);
}

/* The processor's picture is that of picture_rows(). */
static void processor_tests(const PictureSource *in, const uint16_t curve[1024]) {
    static const uint32_t formats[] = { PICTURE_420F, PICTURE_420V };
    static const PictureView views[] = { { 1, 0, 0 }, { 1.1f, 30, -20 }, { 1.05f, -30, 15 }, { 1.3f, 60, 40 }, { 1.5f, 0, 0 } };
    static const double shades[][3] = { { .5, 1, .625 }, { .9, .3, .1 }, { .1, .5, .9 }, { .2, .9, .2 }, { .5, .55, .1 }, { 2.4, 5, 3 } };
    static const uint32_t sizes[][2] = { { 1440, 1080 }, { 4032, 3024 } };
    uint8_t *room = malloc(ASTEROIDS_CAMERA_DRAW_MOST + 4032 * 3024 * 3 / 2 + 4096);
    for (int calm = 0; calm < 2; calm++) for (unsigned c = 0; c < 6; c++) {
        const PictureLook look = { .red = 512, .blue = 410, .lift = c == 4 ? 1.7f : 0 };
        scene(300, shades[c], shades[(c + 1) % 6]);
        PictureSource from = *in;
        uint16_t *values = NULL;
        if (calm) { values = malloc(W * H * 2); for (uint32_t y = 0; y < H; y++) { picture_unpack(raw + y * S, values + y * W, W); for (uint32_t x = 0; x < W; x++) values[y * W + x] = (uint16_t)(values[y * W + x] << 4); } }
        from.calm = values;
        picture_feed(&from, &look, (uint16_t *)(void *)room, 0, 600), picture_feed(&from, &look, (uint16_t *)(void *)room, 600, H);
        for (unsigned f = 0; f < 2; f++) for (unsigned v = 0; v < 5; v++) for (unsigned z = 0; z < 2; z++) {
            if (z && c > 1) continue;
            PictureTarget t = target(formats[f], sizes[z][0], sizes[z][1]);
            PicturePart p;
            uint64_t out[4];
            t.matrix709 = f;
            picture_rows(&from, &look, views[v], curve, &t, 0, t.height);
            CHECK(picture_part(&from, views[v], t.width, t.height, &p), "view %u", v);
            struct asteroids_camera_drawing ask = { W, H, p.left, p.top, p.across, p.down, t.width, t.height, 1, PICTURE_APART, { { 0 } }, { 0 }, 0 };
            picture_matrix(&t, ask.matrix, ask.add);
            for (int i = 1; i < 3; i++) CHECK(ask.matrix[i][0] + ask.matrix[i][1] + ask.matrix[i][2] == 0, "row %d", i);
            CHECK(!processor_model(room, &ask, out), "refused");
            int most[3] = { 0, 0, 0 };
            uint32_t edge[2] = { 0, 0 };
            for (uint32_t y = 0; y < t.height; y += 2) for (uint32_t x = 0; x < t.width; x += 2) {
                const uint8_t *a = room + out[0] + y * out[2] + x, *b = t.plane[0] + y * t.stride[0] + x, *k = room + out[1] + y / 2 * out[2] + x, *l = t.plane[1] + y / 2 * t.stride[1] + x;
                /* Where the two halves meet both are the same place; around it the filters differ. */
                if (y == t.height / 2 && x > 2) for (int i = 0; i < 2; i++) { const uint8_t *q = i ? b : a; if (!edge[i] && abs(q[0] - q[-2]) > 6) edge[i] = x; }
                const int across = (int)(((float)p.left + (float)x * (float)p.across / (float)t.width) / 256);
                if (abs(across - W / 2) < 16) continue;
                if (abs(a[0] - b[0]) > most[0]) most[0] = abs(a[0] - b[0]);
                for (int i = 0; i < 2; i++) if (abs(k[i] - l[i]) > most[1 + i]) most[1 + i] = abs(k[i] - l[i]);
            }
            CHECK(most[0] <= 3 && most[1] <= 3 && most[2] <= 3, "colours %u, format %u, view %u: %d %d %d apart", c, f, v, most[0], most[1], most[2]);
            CHECK(abs((int)edge[0] - (int)edge[1]) <= (int)(4 + 3 * t.width * 256 / p.across), "colours %u, view %u: the edge is at %u and at %u", c, v, edge[0], edge[1]);
            done(&t);
        }
        free(values);
    }
    PicturePart p;
    CHECK(picture_part(in, (PictureView){ 1.3f, 0, 0 }, 1440, 1080, &p) && picture_part(in, PICTURE_ALL, 4032, 3024, &p) && !picture_part(in, (PictureView){ 4, 0, 0 }, 4032, 3024, &p) && !picture_part(in, (PictureView){ 1, 40, 0 }, 1440, 1080, &p) &&
          !picture_part(in, PICTURE_ALL, 160, 120, &p) && picture_part(in, PICTURE_ALL, 1440, 810, &p), "parts");
    free(room);
}
int main(void) {
    large_tests();
    uint16_t curve[1024]; picture_curve(curve);
    CHECK(curve[0] == 0 && curve[1023] == 1023, "%d %d", curve[0], curve[1023]);
    for (int i = 1; i < 1024; i++) CHECK(curve[i] >= curve[i - 1], "%d", i);
    PictureSource in = { raw, W, H, S, NULL };
    /* A grey that the sensor sees with less red and blue; the gains bring it back. */
    const double grey[3] = { .5, 1, .625 }, red[3] = { .9, .3, .1 };
    PictureLook look = { .red = 512, .blue = 410 };
    scene(200, grey, grey);
    static const uint32_t formats[] = { PICTURE_420F, PICTURE_420V, PICTURE_X420, PICTURE_XF20, PICTURE_BGRA };
    static const uint32_t sizes[][2] = { { 1440, 1080 }, { 1920, 1080 }, { 4224, 3024 }, { 160, 120 }, { 1080, 1440 }, { 642, 362 }, { 4896, 4896 } };
    for (unsigned f = 0; f < 5; f++) for (unsigned s = 0; s < 7; s++) for (int m = 0; m < 2; m++) {
        PictureTarget t = target(formats[f], sizes[s][0], sizes[s][1]);
        t.matrix709 = m;
        picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, t.height / 2 & ~1u);
        picture_rows(&in, &look, PICTURE_ALL, curve, &t, t.height / 2 & ~1u, t.height);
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
    picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, 600);
    const uint8_t *p = t.plane[0] + 300 * t.stride[0] + 4 * 600; CHECK(p[2] > 200 && p[0] < 80 && p[1] < 140, "red is %d %d %d", p[2], p[1], p[0]);
    p = t.plane[0] + 300 * t.stride[0] + 4 * 200; CHECK(abs(p[2] - p[0]) < 6, "grey is %d %d %d", p[2], p[1], p[0]);
    done(&t);
    t = target(PICTURE_420F, 800, 600); picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, 600);
    p = t.plane[1] + 150 * t.stride[1] + 600; CHECK(p[1] > 170 && p[0] < 120, "red's chroma %d %d", p[0], p[1]); done(&t);
    t = target(PICTURE_420F, 800, 600); picture_rows(&in, &look, ((PictureView){ 4, 0, 0 }), curve, &t, 0, 600); done(&t);
    for (unsigned f = 0; f < 5; f++) { t = target(formats[f], 642, 362); picture_plain(&t); done(&t); }
    processor_tests(&in, curve);
    /* Highlights stay neutral. */
    scene(5000, grey, grey); t = target(PICTURE_BGRA, 800, 600); picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, 600);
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
        if (s < 3 && !limit) CHECK(abs((int)look.red - 512) < 40 && abs((int)look.blue - 410) < 40, "balance %.0f %.0f", look.red, look.blue);
    }
    /* A camera that gets 2.6 times less light, where the other is at its limit or not far from it: as bright, and without swinging. */
    for (unsigned s = 0; s < 3; s++) {
        static const double dim[] = { 1.1e-4, 5e-5, 2.2e-5 };
        double bright[2] = { 0, 0 };
        for (int which = 0; which < 2; which++) {
            look = PICTURE_LOOK_FIRST, look.most = which ? 2.6f : 1;
            uint64_t pipe[3]; pipe[0] = pipe[1] = pipe[2] = 128000;
            double least = 1e9, most = 0;
            for (int n = 0; n < 60; n++) {
                scene((double)pipe[0] * dim[s] * (which ? 1 / 2.6 : 1), grey, grey);
                picture_judge(&in, pipe[0], &look, NULL);
                look.lift = picture_lift(&look, pipe[0]);
                if (n == 59 || n > 40) { least = fmin(least, look.lift), most = fmax(most, look.lift); }
                if (n < 59) pipe[0] = pipe[1], pipe[1] = pipe[2], pipe[2] = picture_exposure(&look);
            }
            t = target(PICTURE_420F, 800, 600); picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, 600);
            bright[which] = t.plane[0][300 * t.stride[0] + 400]; done(&t);
            CHECK(most <= 2.61 && most - least < .2 && (which || most == 1), "lift %.2f to %.2f", least, most);
        }
        CHECK(fabs(bright[0] - bright[1]) <= 12, "dim place %u: %.0f and %.0f", s, bright[0], bright[1]);
    }
    look = (PictureLook){ .red = 512, .blue = 410 };
    grain_tests(&in, &look, curve);
    in.calm = NULL;
    scene(200, grey, grey); t = target(PICTURE_420F, 1440, 1080);
    clock_t from = clock(); for (int n = 0; n < 10; n++) picture_rows(&in, &look, PICTURE_ALL, curve, &t, 0, 1080);
    printf("camera picture: %s, %.1f ms for 1440x1080\n", bad ? "FAILED" : "ok", (double)(clock() - from) * 100 / CLOCKS_PER_SEC); done(&t);
    return bad != 0;
}
