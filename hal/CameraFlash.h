/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A photo with the light: which frame it is, and what the lights and the exposure do until then. First both shine a little, long enough for the exposure
 * and, in the dark, for a search for the focus. Then they shine brightly for up to half a second, and the exposure is set by what the sensor sees of
 * that: the frame that is right is the photo. Only arithmetic; hal/CameraPlugIn.m has the camera, package/tests/camera_flash.c another one. */
#ifndef ASTEROIDS_CAMERA_FLASH_H
#define ASTEROIDS_CAMERA_FLASH_H
#include "CameraPicture.h"
#define FLASH_TORCH_MA 150.f        /* the torch at its brightest; mA for each of the two lights */
#define FLASH_BEFORE_MA 150u
#define FLASH_MA 600u
#define FLASH_MS 640u               /* the chip's own timer: the software is done long before */
#define FLASH_MOST .42              /* seconds: then the next frame is the photo, as it is */
#define FLASH_APART 1.3             /* seconds from one flash to the next */
#define FLASH_SETTLE 2u             /* frames: the first ones after a change were lit only in part */

typedef enum { FlashNone, FlashBefore, FlashNow } FlashStep;
typedef struct {
    FlashStep step;
    uint32_t frames, tries;         /* frames since the lights were changed */
    uint64_t asked;                 /* the exposure */
    double since, last;             /* of this step; when the last flash was. Seconds */
    bool searched;
    float dark;                     /* the light without ours, by the exposure */
    PictureLook kept;               /* from before */
} CameraFlash;
/* What there is to do: the lights (-1: nothing, else mA, for FLASH_MS if they are the bright ones), the exposure (0: nothing), a search for the focus; and
 * whether this frame is the photo, to be shown with `look`. */
typedef struct { int light; uint64_t expose; bool search, photo; PictureLook look; } FlashTurn;

/* This frame alone: its light by the exposure, how much more of that it should have had, and its colours. */
static inline float flash_seen(const PictureSource *in, uint64_t exposure, PictureLook *look, float *ratio) {
    uint32_t mean = 0;
    const uint64_t e = exposure ? exposure : 1;
    *look = (PictureLook){ .red = look->red, .blue = look->blue, .exposure = e, .most = 4 };
    picture_judge(in, e, look, &mean);
    *ratio = 2 * (float)look->exposure / (float)e - 1;          /* it goes half of the way */
    look->exposure = e;
    return (float)(mean ? mean : 1) / (float)e;
}
static inline uint64_t flash_exposure(float e) { return e < (float)PICTURE_EXPOSURE_MIN ? PICTURE_EXPOSURE_MIN : e > (float)PICTURE_EXPOSURE_MAX ? PICTURE_EXPOSURE_MAX : (uint64_t)e; }

/* look: the camera's, which is as before when it is over. level: the exposure is right; busy: a search goes on; unsure: there should be one. */
static inline FlashTurn flash_begin(CameraFlash *f, const PictureSource *in, uint64_t exposure, const PictureLook *look, double now) {
    PictureLook seen = *look;
    float ratio;
    *f = (CameraFlash){ .step = FlashBefore, .since = now, .last = f->last, .kept = *look };
    f->dark = flash_seen(in, exposure, &seen, &ratio);
    return (FlashTurn){ .light = (int)FLASH_BEFORE_MA };
}
static inline FlashTurn flash_frame(CameraFlash *f, const PictureSource *in, uint64_t exposure, const PictureLook *look, bool level, bool busy, bool unsure, double now) {
    FlashTurn turn = { .light = -1, .look = *look };
    float ratio;
    f->frames++;
    if (f->step == FlashNone || f->frames <= FLASH_SETTLE) return turn;
    const float light = flash_seen(in, exposure, &turn.look, &ratio);
    if (f->step == FlashBefore) {
        if (unsure && !f->searched) {
            f->searched = turn.search = true;
            return turn;
        }
        const double most = f->searched ? 3 : .8;
        if (((!level || busy) && now - f->since < most) || (f->last > 0 && now - f->last < FLASH_APART)) return turn;
        /* What ours add grows with their current, a little less than that; the rest stays. */
        const float ours = light > f->dark ? light - f->dark : 0, bright = f->dark + ours * .9f * (float)FLASH_MA / (float)FLASH_BEFORE_MA;
        f->asked = turn.expose = flash_exposure((float)exposure * ratio * light / fmaxf(bright, light));
        f->step = FlashNow, f->frames = 0, f->since = f->last = now;
        turn.light = (int)FLASH_MA;
        return turn;
    }
    const bool late = now - f->since >= FLASH_MOST;
    if (exposure != f->asked && !late && f->frames < 8) return turn;
    const uint64_t better = flash_exposure((float)exposure * ratio);
    if (!late && f->tries < 3 && (ratio < .8f || ratio > 1.25f) && better != exposure) {
        f->asked = turn.expose = better, f->tries++;
        f->frames = 0;
        return turn;
    }
    turn.photo = true;
    turn.look.lift = ratio > 1.1f ? fminf(ratio, 2) : 1;        /* what the sensor could not do */
    turn.light = 0;
    turn.expose = picture_exposure(&f->kept);
    f->step = FlashNone, f->frames = 0;
    return turn;
}
/* iOS fires by itself (automatic) when a frame's NormalizedSNR is below 16: from some 40 lux down. */
static inline bool flash_dark(bool was, uint64_t exposure) { return exposure > (uint64_t)((was ? .35 : .6) * PICTURE_EXPOSURE_MAX); }
#endif
