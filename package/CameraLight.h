/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The two lights beside the rear cameras: outputs 0 and 3 of the flash driver in the power chip PM7550 (SPMI SID 1, peripheral 0xee), always both at
 * once. What the board allows (qcom,pm8350c-flash-led in its device tree) is 500 mA each for good and 1500 mA for 1.28 s; the limits here are far
 * below that. A flash ends by the chip's own timer, whatever becomes of the software. The registers' meaning is as Linux's leds-qcom-flash.c has it.
 * Only register accesses, so a host test can stand in for the chip (tests/camera_host.cpp). */
#ifndef ASTEROIDS_CAMERA_LIGHT_H
#define ASTEROIDS_CAMERA_LIGHT_H
#include <stdbool.h>
#include <stdint.h>
enum {
    LightPeripheral = 0x1ee,    /* SID and peripheral */
    LightSteadyMost = 150, LightFlashMost = 600,    /* mA for each of the two */
    LightLongest = 640,         /* ms of a flash */
    LightPause = 1000,          /* ms from the start of one flash to the next */
    LightForgotten = 10000,     /* ms: nobody has asked for the light again since then, so it goes off */
    LightType = 0x04, LightFaults = 0x06, LightState = 0x07, LightTimer = 0x3e, LightCurrent = 0x42, LightModule = 0x46, LightStep = 0x49, LightStrobe = 0x4a, LightOn = 0x4e, LightClamp = 0xed,
    LightBoth = 1 << 0 | 1 << 3,
    LightShort = 1 << 0 | 1 << 6,                   /* of LightFaults, two bits for each output */
    /* Of LightState. Stopped: the battery is too low, the chip or its supply too hot; Warm: half of the current has to do. */
    LightStopped = 1 << 0 | 1 << 4 | 1 << 6, LightWarm = 1 << 5,
};
struct camera_light {
    void *context;
    int (*read)(void *context, uint8_t at, uint8_t *value);         /* 0 or an error */
    int (*write)(void *context, uint8_t at, uint8_t value);
    unsigned steady;            /* mA of each now, when it is on for good; else 0 */
    uint8_t state, faults;      /* as they were read last */
};
enum { LightOk, LightNoChip = -1, LightNoAnswer = -2, LightRefused = -3, LightBroken = -4 };

static inline int camera_light_off(struct camera_light *l) {
    l->steady = 0;
    const int a = l->write(l->context, LightOn, 0), b = l->write(l->context, LightModule, 0);
    return a || b ? LightNoAnswer : LightOk;
}
/* mA for each of the two, and for how many milliseconds; 0: until it is changed. The same again looks after its state, too. Off is tried even when
 * the chip does not say what it is. */
static inline int camera_light_set(struct camera_light *l, unsigned ma, unsigned ms) {
    uint8_t type[2] = { 0, 0 };
    if (l->read(l->context, LightType, &type[0]) || l->read(l->context, LightType + 1, &type[1])) return ma ? LightNoAnswer : camera_light_off(l);
    if (type[0] != 0x18 || type[1] != 0x07) return LightNoChip;
    if (!ma) return camera_light_off(l);
    if (l->read(l->context, LightState, &l->state)) return camera_light_off(l), LightNoAnswer;
    if (l->state & LightStopped) return camera_light_off(l), LightRefused;
    if (ma > (ms ? LightFlashMost : LightSteadyMost)) ma = ms ? LightFlashMost : LightSteadyMost;
    if (ms > LightLongest) ms = LightLongest;
    if (ms && ms < 10) ms = 10;
    if (l->state & LightWarm) ma /= 2;
    /* Steps of 12.5 mA for a flash, of 5 mA else; the register has one less than their number. */
    const unsigned steps = ms ? ma * 2 / 25 : ma / 5;
    const uint8_t current = (uint8_t)(steps ? steps - 1 : 0);
    int rc = 0;
#define LIGHT_WRITE(at, value) do { if (!rc) rc = l->write(l->context, (uint8_t)(at), (uint8_t)(value)); } while (0)
    if (!ms && l->steady) {     /* only brighter or darker, without a gap */
        LIGHT_WRITE(LightCurrent, current);
        LIGHT_WRITE(LightCurrent + 3, current);
    } else {
        LIGHT_WRITE(LightOn, 0);
        LIGHT_WRITE(LightModule, 0);
        LIGHT_WRITE(LightStep, ms ? 0 : LightBoth);
        LIGHT_WRITE(LightClamp, LightSteadyMost / 5 - 1);       /* the chip's own limit for steps of 5 mA */
        for (unsigned i = 0; i < 4; i += 3) {
            LIGHT_WRITE(LightCurrent + i, current);
            LIGHT_WRITE(LightTimer + i, ms ? 0x80 | ms / 10 : 0);
            LIGHT_WRITE(LightStrobe + i, 1);        /* by software */
        }
        LIGHT_WRITE(LightModule, 0x80);
        LIGHT_WRITE(LightOn, LightBoth);
    }
#undef LIGHT_WRITE
    l->steady = rc || ms ? 0 : ma;
    if (rc || l->read(l->context, LightFaults, &l->faults)) return camera_light_off(l), LightNoAnswer;
    if (l->faults & LightShort) return camera_light_off(l), LightBroken;
    return LightOk;
}
#endif
