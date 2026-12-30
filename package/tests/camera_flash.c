/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* hal/CameraFlash.h with rooms, things and lights that are made up here: an exposure shows two frames later, a light at once, but only in a part of the
 * frame that is just being taken. */
#include "../../hal/CameraFlash.h"
#include <stdio.h>
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); puts(""); } } while (0)
enum { W = 256, H = 192, S = W / 4 * 5 };
static uint8_t raw[S * H + 16];
/* room: the light there; gain: what 100 mA add in the middle, and a third of it at the edge. Green values of 959 at the longest exposure. Our light is bluer. */
static void take(float room, float gain, float ma, float part, uint64_t exposure) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W / 4; x++) {
        const bool middle = x > 14 && x < 50 && y > 40 && y < 150;
        const float ours = gain * ma / 100 * (middle ? 1 : .33f) * ((float)y / H < part ? 1 : 0), by = (float)exposure / (float)PICTURE_EXPOSURE_MAX;
        const float green = (room + ours) * by, red = (room * .75f + ours * .5f) * by, blue = (room * .4f + ours * .7f) * by;
        const float v[2][2] = { { red, green }, { green, blue } };
        uint8_t *p = raw + y * S + x * 5;
        for (int i = 0; i < 4; i++) p[i] = (uint8_t)fminf(255, (v[y & 1][i & 1] + PICTURE_BLACK) / 4 + .5f);
        p[4] = 0;
    }
}
static uint32_t mean_of(float lift) {
    PictureLook look = { .red = 256, .blue = 256, .exposure = 1 };
    const PictureSource in = { raw, W, H, S, NULL };
    uint32_t mean;
    picture_judge(&in, 0, &look, &mean);
    return (uint32_t)((float)mean * lift);
}
/* One photo; rate: frames a second; search: how many frames a search takes, 0: none is needed. */
static void photo(const char *name, float room, float gain, double rate, int search, float low, float high) {
    CameraFlash f = { .step = FlashNone };
    PictureLook look = PICTURE_LOOK_FIRST;
    look.exposure = PICTURE_EXPOSURE_MAX, look.most = 4;
    const PictureSource in = { raw, W, H, S, NULL };
    uint64_t at[3] = { PICTURE_EXPOSURE_MAX, PICTURE_EXPOSURE_MAX, PICTURE_EXPOSURE_MAX };
    float ma = 0, before = 0;
    int began = -1, busy = 0, photos = 0, steps = 0;
    double flashed = -1, now = 100;
    bool sure = !search, asked = false, level = false;
    PictureLook kept = look;
    for (int n = 0; n < 400 && !photos; n++, now += 1 / rate) {
        if (flashed >= 0 && now - flashed > FLASH_MS / 1000.) { CHECK(false, "%s: the light has ended by itself", name); ma = 0; }
        /* The light changed while this frame was taken: its upper part is as before. */
        take(room, gain, before, 1, at[0]);
        if (before != ma) { static uint8_t old[S * H]; memcpy(old, raw, sizeof old); take(room, gain, ma, 1, at[0]); memcpy(raw, old, S * H / 2); }
        before = ma;
        const uint64_t exposure = at[0];
        at[0] = at[1], at[1] = at[2];
        FlashTurn t = { .light = -1 };
        if (busy && !--busy) sure = true;
        if (n < 40) ;
        else if (f.step == FlashNone) kept = look, began = n, t = flash_begin(&f, &in, exposure, &look, now);
        else t = flash_frame(&f, &in, exposure, &look, level, busy, !sure, now);
        if (t.search) { CHECK(!asked && ma == FLASH_BEFORE_MA, "%s: a search with %.0f mA", name, ma); asked = true, busy = search; }
        if (t.photo) {
            photos++;
            const uint32_t mean = mean_of(t.look.lift);
            CHECK(ma == FLASH_MA && !t.light && t.expose == picture_exposure(&kept), "%s: %.0f mA then %d", name, ma, t.light);
            CHECK((float)mean >= low && (float)mean <= high, "%s: brightness %u", name, mean);
            CHECK(t.look.red > 256 && t.look.red < 600 && t.look.blue > 256 && t.look.blue < 800, "%s: gains %.0f %.0f", name, t.look.red, t.look.blue);
            printf("%s: after %.2f s, light %.2f s, %d exposures, brightness %u, lift %.2f\n", name, (n - began) / rate, now - flashed, steps, mean, t.look.lift);
        }
        if (t.light > (int)FLASH_BEFORE_MA) flashed = now;
        if (t.light >= 0) ma = (float)t.light;
        if (t.expose) at[2] = t.expose, steps++;
        else if (f.step != FlashNow && !busy && n % 3 == 0) {
            uint32_t mean;
            picture_judge(&in, exposure, &look, &mean);
            level = picture_exposure(&look) == exposure, at[2] = picture_exposure(&look);
        }
    }
    CHECK(photos == 1 && asked == !!search, "%s: %d photos", name, photos);
}
int main(void) {
    photo("a face in the dark", 1, 60, 30, 0, 90, 220);
    photo("with a search", 1, 60, 30, 28, 90, 220);
    photo("very near", 1, 900, 30, 0, 90, 220);
    photo("far away", 2, 1, 30, 0, 4, 220);
    photo("a dim room", 60, 40, 30, 0, 90, 220);
    photo("by day", 2500, 40, 30, 0, 90, 220);
    photo("15 frames a second", 3, 200, 15, 0, 60, 260);
    photo("7 frames a second", 3, 200, 7, 0, 30, 400);
    photo("a search without an end", 1, 60, 30, 1000, 90, 220);
    /* Two in a row: the lights rest in between. */
    CameraFlash f = { .last = 99.5 };
    PictureLook look = PICTURE_LOOK_FIRST;
    const PictureSource in = { raw, W, H, S, NULL };
    take(1, 60, 150, 1, look.exposure);
    flash_begin(&f, &in, look.exposure, &look, 100);
    double now = 100;
    while (f.step == FlashBefore && now < 110) now += .033, flash_frame(&f, &in, look.exposure, &look, true, false, false, now);
    CHECK(now >= 100.8 && now < 100.9, "the second one after %.2f s", now - 99.5);
    CHECK(!flash_dark(false, PICTURE_EXPOSURE_MAX / 2) && flash_dark(true, PICTURE_EXPOSURE_MAX / 2) && flash_dark(false, PICTURE_EXPOSURE_MAX) && !flash_dark(true, PICTURE_EXPOSURE_MAX / 4), "dark");
    printf("camera flash: %s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
