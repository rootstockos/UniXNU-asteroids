/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The camera hardware of the Phone (3a), step by step: its clocks, the two regulator chips of the camera modules, a module's power and its
 * chip ID over the camera's own I2C, and raw pictures of the ultrawide camera (Sony IMX355) through PHY 3, the receiver (CSID 0) and the
 * frame writer (TFE 0). Nothing here knows the kernel: the owner (CameraProbe.cpp, or the test on the Mac) gives the access. No interrupts:
 * everything is asked for. Whatever a step switched on is off again when it returns. */
#ifndef CAMERA_HW_H
#define CAMERA_HW_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "QcomCamCci.h"
#ifdef __cplusplus
extern "C" {
#endif

enum camera_region {CameraGcc, CameraTlmm, CameraCc, CameraCci1, CameraPhy3, CameraIsp, CameraNoc, CameraRegions};
/* What a boot argument camera=N asks for. */
enum camera_level {CameraSurvey = 1, CameraSupplies, CameraIdentify, CameraBars, CameraPicture};
/* The step that was reached; with an error, the one that failed. */
enum camera_step {CameraStepNone, CameraStepSurvey, CameraStepSupplies, CameraStepRails, CameraStepClocks, CameraStepPower, CameraStepBus,
                  CameraStepSensor, CameraStepMemory, CameraStepReceiver, CameraStepStream, CameraStepBars, CameraStepPicture, CameraStepDone};

struct camera_io {
    QcomCamOps ops;                                   /* registers: region is a camera_region */
    void *context;
    void (*sleep)(void *context, unsigned ms);
    int (*rails)(void *context);                      /* the SoC's own supplies; 0 when they are up */
    int (*reset)(void *context, unsigned chip, bool released);   /* the reset line of regulator chip 0 or 1 */
    /* Two buffers of CAMERA_FRAME bytes which the frame writer sees at iova; and one of them made visible to the processor. */
    int (*memory)(void *context, uint32_t iova[2]);
    const uint8_t *(*picture)(void *context, unsigned buffer);
    uint32_t (*fault)(void *context);                 /* the writer's translation faults, 0: none */
    void (*say)(void *context, const char *step);     /* before each step, so that a hang has a name */
};

/* 1600x1200 of the sensor's 1640x1232 (3280x2464, two by two): a line is 2000 bytes, whole for a writer of 16 bytes. */
#define CAMERA_WIDTH 1600u
#define CAMERA_HEIGHT 1200u
#define CAMERA_LINE (CAMERA_WIDTH / 4 * 5)
#define CAMERA_FRAME (CAMERA_LINE * CAMERA_HEIGHT)
/* The small picture for the log: means of 40x40 pixels, red, green and blue in the sensor's 10 bits. */
#define CAMERA_COLUMNS 40u
#define CAMERA_ROWS 30u

struct camera_found {uint8_t address; uint16_t id; uint32_t bus;};   /* bus: the last answer of the I2C engine, 0 good */
struct camera_state {
    int32_t level, step, error;
    uint32_t at, value;                               /* the register an error is about */
    uint32_t gcc[7], gdsc, pins[8], bus[2], levels;   /* survey */
    uint8_t chip[2][4];                               /* the regulator chips: ID (2 bytes), enabled outputs, answered */
    uint32_t stopped;                                 /* a clock that was not essential and did not start (offset) */
    uint32_t cci;                                     /* the I2C engine's version */
    struct camera_found found[2];                     /* ultrawide, tele */
    uint32_t csid, tfe;                               /* versions */
    uint32_t frames, polls, receiver, path, top, writer, violation, overflow, size, fault, packets, crc, ecc, measured, phy[4];
    uint32_t lines, gain;                             /* exposure */
    uint32_t mean[3];
    char bars[9];                                     /* what the test picture's eight bars are: WYCGMRBK when all is right */
    bool has_picture;
    uint16_t small[CAMERA_ROWS][CAMERA_COLUMNS][3];
};

int camera_run(const struct camera_io *io, struct camera_state *s, int level);
/* Log rows: 0 when index is past the last. */
int camera_row(const struct camera_state *s, unsigned index, char *out, size_t cap);

/* For the tests. */
int camera_rail_code(unsigned output, unsigned millivolts);
uint8_t camera_settle(uint32_t link_hz, uint32_t timer_hz);
void camera_shrink(const uint8_t *raw, uint16_t small[CAMERA_ROWS][CAMERA_COLUMNS][3], uint32_t mean[3]);
#ifdef __cplusplus
}
#endif
#endif
