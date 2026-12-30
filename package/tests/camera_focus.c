/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraFocus.h with a lens that is made up here: things at one or two distances, blurred by how far the lens is from their place, grain, and
 * the driver's steps and delays (package/CameraProbe.cpp). */
#include "../../hal/CameraFocus.h"
#include <stdio.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { W = 1024, H = 768, S = W / 4 * 5 };
static uint8_t raw[S * H + 16];
static float place[W * H], sums[(W + 1) * (H + 1)], normal[65536];
static uint32_t seed = 1;
static float chance(void) { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (float)(seed >> 8) / 16777216.f; }
static void place_sum(void) { for (int y = 0; y < H; y++) { float row = 0; for (int x = 0; x < W; x++) row += place[y * W + x], sums[(y + 1) * (W + 1) + x + 1] = sums[y * (W + 1) + x + 1] + row; } }
static void place_make(uint32_t from, float contrast) {
    seed = from;
    for (int i = 0; i < W * H; i++) place[i] = 1;
    for (int n = 0; n < 500 && contrast > 0; n++) {
        int size = 4 + (int)(chance() * chance() * 120), cx = (int)(chance() * W), cy = (int)(chance() * H);
        float by = 1 + (chance() - .5f) * contrast;
        for (int y = cy - size < 0 ? 0 : cy - size; y < cy + size && y < H; y++) for (int x = cx - size < 0 ? 0 : cx - size; x < cx + size && x < W; x++) place[y * W + x] *= by;
    }
    for (int i = 0; i < W * H; i++) place[i] = fminf(fmaxf(place[i], .1f), 5);
    place_sum();
}
/* A lit telephone on a table in the dark: smooth colours, a ring and a few signs, and grain on everything. */
static void place_screen(uint32_t from) {
    seed = from;
    const float tilt = chance() * .5f - .25f, cx = W * (.4f + .2f * chance()), cy = H * (.4f + .2f * chance()), rx = W * (.4f + .2f * chance()), ry = H * (.4f + .2f * chance());
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        const float right = ((float)x - cx) + ((float)y - cy) * tilt, down = ((float)y - cy) - ((float)x - cx) * tilt, ring = hypotf((float)x - rx, (float)y - ry);
        float p = .02f;
        if (fabsf(right) < W * .31f && fabsf(down) < W * .14f) {
            p = .6f + .5f * sinf(right / 150 + down / 250);
            if (right < -W * .25f && right > -W * .27f && fmodf(down + 4000, 20) < 11) p = 1.3f;
            if (ring < 12) p = ring < 4 ? 1 : .05f;
        }
        place[y * W + x] = p;
    }
    place_sum();
}
/* What is sharp at which position: the left and the right half. blur: pixels to each side for a position off. */
typedef struct { float left, right, light, grain, blur; } View;
static void see(const View *v, uint32_t lens) {
    static uint64_t at = 5;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        const float r = fabsf((float)lens - (x < W / 2 ? v->left : v->right)) * v->blur;
        const int n = (int)r; const float part = r - (float)n;
        float value = 0;
        for (int k = 0; k < 2; k++) {
            int a = x - n - k < 0 ? 0 : x - n - k, b = x + n + k + 1 > W ? W : x + n + k + 1, c = y - n - k < 0 ? 0 : y - n - k, d = y + n + k + 1 > H ? H : y + n + k + 1;
            value += (k ? part : 1 - part) * (sums[d * (W + 1) + b] - sums[c * (W + 1) + b] - sums[d * (W + 1) + a] + sums[c * (W + 1) + a]) / (float)((b - a) * (d - c));
        }
        value *= v->light;
        at += 0x9e3779b97f4a7c15ull;
        uint64_t z = at; z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9ull, z = (z ^ z >> 27) * 0x94d049bb133111ebull, z ^= z >> 31;      /* nothing in it may repeat from row to row */
        int p = 64 + (int)lroundf(value + normal[z >> 48] * sqrtf(v->grain * value + v->grain * v->grain));
        p = p < 0 ? 0 : p > 1023 ? 1023 : p;
        uint8_t *to = raw + y * S + x / 4 * 5; const unsigned s = 2 * (x & 3);
        to[x & 3] = (uint8_t)(p >> 2), to[4] = (uint8_t)((to[4] & ~(3u << s)) | (unsigned)(p & 3) << s);
    }
}
/* The driver: at most 128 a frame, and the frame after a step is no use. */
static uint32_t lens = 512, looked;
static const PictureSource in = { raw, W, H, S, NULL };
static int run(Focus *f, const View *v, FocusWindow w, int most, bool until_done) {
    static bool moved;
    for (int n = 1; n <= most; n++) {
        const uint32_t was = lens;
        FocusSharp sharp = { 0, 0, 0, 0, 0, 0, 0 };
        if (!moved) see(v, lens), sharp = focus_sharp(&in, w), looked++;
        const bool done = focus_frame(f, lens, moved, sharp);
        CHECK(f->want >= FOCUS_LOW && f->want <= FOCUS_HIGH, "wants %u", f->want);
        lens = f->want > lens + 128 ? lens + 128 : f->want + 128 < lens ? lens - 128 : f->want;
        moved = lens != was;
        if (done && until_done) return n;
    }
    return most;
}
static void others(int *near_, int *far_) {
    float dark_off = 0;
    static const FocusWindow left = { 50, 250, 450, 750 }, right = { 550, 250, 950, 750 };
    /* Something else comes before the camera: near or far from the last place, it finds it by itself, once. */
    for (int far = 0; far < 2; far++) {
        place_make(21, 1.2f);
        View v = { 400, 400, 200, .3f, .1f };
        Focus f = FOCUS_NEW; lens = 512; focus_search(&f, true); run(&f, &v, FOCUS_MIDDLE, 200, true);
        v.left = v.right = far ? 860 : 470; place_make(22, 1.2f);
        const int n = run(&f, &v, FOCUS_MIDDLE, 200, true); *(far ? far_ : near_) = n;
        CHECK(n < 100 && fabsf((float)f.want - v.left) < 8 && f.searches == 2, "a new thing at %.0f: %u after %d, %u searches", (double)v.left, f.want, n, f.searches);
        run(&f, &v, FOCUS_MIDDLE, 30, false); CHECK(f.searches == 2, "searches on: %u", f.searches);
        /* Held, it does not. */
        f.held = true; v.left = v.right = 600; run(&f, &v, FOCUS_MIDDLE, 40, false); CHECK(f.searches == 2, "searches though held");
    }
    /* Two distances: the window decides. */
    place_make(31, 1.2f);
    View two = { 300, 700, 200, .3f, .1f };
    Focus f = FOCUS_NEW; lens = 512;
    focus_search(&f, true); run(&f, &two, left, 200, true); CHECK(abs((int)f.want - 300) < 8, "left %u", f.want);
    focus_search(&f, true); run(&f, &two, right, 200, true); CHECK(abs((int)f.want - 700) < 8, "right %u", f.want);
    focus_go(&f, 555); run(&f, &two, right, 20, true); CHECK(lens == 555 && !focus_busy(&f), "by hand %u", lens);
    focus_go(&f, 5000); run(&f, &two, right, 20, true); CHECK(lens == FOCUS_HIGH, "by hand %u", lens);
    /* A wall and darkness: it ends where it began, says so, and does not go on for ever. */
    for (int dark = 0; dark < 2; dark++) {
        place_make(41, 0); View wall = { 400, 400, dark ? .2f : 150, 1, .1f };
        f = FOCUS_NEW; lens = 512; focus_search(&f, true);
        const int n = run(&f, &wall, FOCUS_MIDDLE, 200, true); CHECK(!f.found && f.want == 512 && n < (dark ? 100 : 60), "nothing to see: %d, %u after %d", f.found, f.want, n);
        run(&f, &wall, FOCUS_MIDDLE, 40, false); CHECK(f.searches == 1, "searches in the dark: %u", f.searches);
    }
    /* Hardly any light, but something to see: the grain must not decide. Each time near the right place, which the first video of the Camera app missed by far. */
    for (uint32_t i = 0; i < 4; i++) {
        place_screen(i * 77 + 82); View screen = { i & 1 ? 900 : 800, i & 1 ? 900 : 800, 20, 4, .0675f };
        f = FOCUS_NEW; lens = 512; focus_search(&f, true); run(&f, &screen, FOCUS_MIDDLE, 200, true);
        const float off = fabsf((float)f.want - screen.left);
        dark_off = fmaxf(dark_off, off); CHECK(f.found && off < 50, "a screen in the dark at %.0f: %u, %d", (double)screen.left, f.want, f.found);
    }
    printf("camera focus: a screen in the dark, off by %.0f at most\n", (double)dark_off);
    /* The scene changes in the middle of a search: in the end it is right. */
    place_make(51, 1.2f); View v = { 300, 300, 200, .3f, .1f };
    f = FOCUS_NEW; lens = 512; focus_search(&f, true); run(&f, &v, FOCUS_MIDDLE, 25, false);
    v.left = v.right = 650; place_make(52, 1.2f); run(&f, &v, FOCUS_MIDDLE, 220, false);
    CHECK(!focus_busy(&f) && abs((int)f.want - 650) < 8, "after a change %u, %u searches", f.want, f.searches);
    /* Off and on again after a second each time, as from 1x to 2x and back: each search goes on from what the last one saw, and is done soon. */
    place_make(61, 1.2f); v = (View){ 700, 700, 200, .3f, .1f }; f = FOCUS_NEW; lens = 512;
    int visits = 0;
    for (; visits < 6 && !f.sure; visits++) { focus_search(&f, !f.found); run(&f, &v, FOCUS_MIDDLE, 30, true); if (f.sure) break; focus_leave(&f); CHECK(!focus_busy(&f) && !f.sure, "goes on"); lens = 512; }
    CHECK(f.sure && visits <= 3 && abs((int)f.want - 700) < 8, "after %d visits at %u", visits, f.want);
    /* Before something that never stays the same it does not search on and on. */
    f = FOCUS_NEW; lens = 512; focus_search(&f, true); run(&f, &v, FOCUS_MIDDLE, 200, true);
    int busy = 0; const uint32_t searches = f.searches;
    for (int i = 0; i < 600; i++) { if (i % 24 == 0) { place_make(70 + (uint32_t)(i / 24 % 5), i / 24 & 1 ? .3f : 1.2f); v.left = v.right = 300 + (float)(i / 24 * 137 % 500); } run(&f, &v, FOCUS_MIDDLE, 1, false); busy += focus_busy(&f); }
    printf("camera focus: before something that changes all the time %u searches in 600 frames, busy for %d\n", f.searches - searches, busy);
    CHECK(f.searches - searches <= 9 && busy < 420, "%u searches, busy for %d of 600", f.searches - searches, busy);
    /* A lens that never arrives. */
    f = FOCUS_NEW; focus_search(&f, true); lens = 512; int n = 0;
    while (!focus_frame(&f, 512, false, (FocusSharp){ 1, 1, 100, 0, 0, 0, 0 }) && n < 1000) n++;
    CHECK(n < 250 && !focus_busy(&f) && !f.found, "stuck %d", n);
}
/* 0 to 4: a fifth of the places each, and the last one the rest; without a number everything. */
int main(int argc, char **argv) {
    const int part = argc > 1 ? atoi(argv[1]) : -1;
    for (int i = 0; i < 65536; i++) normal[i] = sqrtf(-2 * logf(1 - chance())) * cosf(6.2831853f * chance());
    int longest = 0, near_ = 0, far_ = 0; float worst = 0;
    /* Wherever the place is, in good and bad light, for a lens that blurs quickly and one that does so slowly. */
    static const float places[] = { 212, 260, 300, 415, 512, 640, 777, 900, 955 };
    for (unsigned p = 0; p < sizeof places / sizeof *places; p++) if (part < 0 || p % 5 == (unsigned)part) for (int light = 0; light < 2; light++) for (int slow = 0; slow < 2; slow++) {
        place_make(p + 7, light ? .7f : 1.2f);
        View v = { places[p], places[p], light ? 20 : 200, light ? 1.5f : .3f, slow ? .04f : .13f };
        Focus f = FOCUS_NEW; lens = 512;
        focus_search(&f, true);
        const int n = run(&f, &v, FOCUS_MIDDLE, 200, true);
        const float off = fabsf((float)f.want - places[p]) * v.blur;
        longest = n > longest ? n : longest, worst = off > worst ? off : worst;
        CHECK(f.found && off < 1 && lens == f.want, "place %.0f, light %d, slow %d: %u after %d frames", (double)places[p], light, slow, f.want, n);
        /* And it stays there. */
        const uint32_t want = f.want; run(&f, &v, FOCUS_MIDDLE, 20, false); CHECK(f.want == want && f.searches == 1, "left its place: %u, %u", want, f.want);
    }
    if (part < 0 || part == 4) others(&near_, &far_);
    printf("camera focus %d: %s, %d frames at most, %d and %d after a change, off by %.2f pixels at most\n", part, bad ? "FAILED" : "ok", longest, near_, far_, (double)worst);
    return bad != 0;
}
