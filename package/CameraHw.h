/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The camera hardware of the Phone (3a), step by step: its clocks, the two regulator chips of the camera modules, a module's power and its
 * chip ID over the camera's own I2C, and raw pictures of one of the four cameras through its PHY, the receiver (CSID 0) and the frame writer
 * (TFE 0). Nothing here knows the kernel: the owner (CameraProbe.cpp, or the test on the Mac) gives the access. No interrupts:
 * everything is asked for. Whatever a step switched on is off again when it returns; only camera_open() leaves cameras on, until
 * camera_close(). */
#ifndef CAMERA_HW_H
#define CAMERA_HW_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "QcomCamCci.h"
#ifdef __cplusplus
extern "C" {
#endif

enum camera_region {CameraGcc, CameraTlmm, CameraCc, CameraCci0, CameraCci1, CameraPhy, CameraIsp, CameraNoc, CameraRegions};
/* The cameras. The ultrawide one's settings are here; the others need the settings the phone came with (scripts/camera_sensors.py). */
enum camera_which {CameraUltrawide, CameraTele, CameraMain, CameraFront, Cameras};
/* What a boot argument camera=N asks for. */
enum camera_level {CameraSurvey = 1, CameraSupplies, CameraIdentify, CameraBars, CameraPicture, CameraService};
/* The step that was reached; with an error, the one that failed. */
enum camera_step {CameraStepNone, CameraStepSurvey, CameraStepSupplies, CameraStepRails, CameraStepClocks, CameraStepPower, CameraStepBus,
                  CameraStepSensor, CameraStepMemory, CameraStepReceiver, CameraStepStream, CameraStepBars, CameraStepPicture, CameraStepDone};

struct camera_io {
    QcomCamOps ops;                                   /* registers: region is a camera_region */
    void *context;
    void (*sleep)(void *context, unsigned ms);
    int (*rails)(void *context);                      /* the SoC's own supplies; 0 when they are up */
    int (*reset)(void *context, unsigned chip, bool released);   /* the reset line of regulator chip 0 or 1 */
    /* CAMERA_SLOTS buffers of at least `bytes` bytes, which the frame writer sees at iova and each CAMERA_STEP further; and what it wrote into
     * one, made visible to the processor. */
    int (*memory)(void *context, uint32_t bytes, uint32_t *iova);
    const uint8_t *(*picture)(void *context, unsigned slot);
    const uint16_t *(*settings)(void *context, uint16_t id, uint32_t *count);   /* a sensor's settings, null: there are none */
    uint32_t (*fault)(void *context);                 /* the writer's translation faults, 0: none */
    void (*say)(void *context, const char *step);     /* before each step, so that a hang has a name */
    void (*closing)(void *context);                   /* may be null: the clocks go off next; whoever joined them leaves now */
};

/* What a camera gives: RAW10, `line` bytes of pixels a line; whether the writer adds some to the end of a line is for the reader to see. */
struct camera_shape {uint32_t width, height, line, order; bool turned;};
enum camera_order {CameraRedFirst, CameraGreenRed, CameraGreenBlue};      /* the first two colours of the first line */
/* Settings: a word kind << 12 | n, then for writes the register and n values. */
enum camera_setting {SettingWords, SettingBytes, SettingPause /* n: tenths of a millisecond */, SettingStart = 15 /* what follows starts the pictures */};

/* The ultrawide camera: 1600x1200 of the sensor's 1640x1232 (3280x2464, two by two): a line is 2000 bytes, whole for a writer of 16 bytes. */
#define CAMERA_WIDTH 1600u
#define CAMERA_HEIGHT 1200u
#define CAMERA_LINE (CAMERA_WIDTH / 4 * 5)
#define CAMERA_FRAME (CAMERA_LINE * CAMERA_HEIGHT)
#define CAMERA_SLOTS 3u          /* one is written, one is the latest, one is being read */
#define CAMERA_MOST 0xf00000u    /* the largest frame: 4096x3072 */
#define CAMERA_STEP 0x1000000u
/* The small picture for the log: means of 40x40 pixels, red, green and blue in the sensor's 10 bits. */
#define CAMERA_COLUMNS 40u
#define CAMERA_ROWS 30u

/* How far a camera is. A ready one has its power and its settings and sends nothing: from there to its first picture it is a tenth of a second
 * or two, from the start, for the tele camera, more than half a second. */
enum camera_stage {ModuleOff, ModulePowered, ModuleReleased, ModuleKnown, ModuleReady};
struct camera_found {uint8_t address; uint16_t id; uint32_t bus;};   /* bus: the last answer of the I2C engine, 0 good */
struct camera_state {
    int32_t level, step, error;
    uint32_t at, value;                               /* the register an error is about */
    uint32_t gcc[7], gdsc, pins[8], bus[4], levels;   /* survey; bus: each line's two registers */
    uint8_t chip[2][4];                               /* the regulator chips: ID (2 bytes), enabled outputs, answered */
    uint32_t stopped;                                 /* a clock that was not essential and did not start (offset) */
    uint32_t cci;                                     /* the I2C engine's version */
    struct camera_found found[Cameras];
    uint32_t idle, stuck[3];                          /* the buses' lines before an ID is asked for; without an answer: again, and the engine's state */
    uint32_t which;                                   /* the camera in use */
    uint32_t link;                                    /* and the set of values its link was tried with */
    uint32_t csid, tfe;                               /* versions */
    uint32_t asked, frames, polls, receiver, path, top, writer, violation, overflow, size, fault, packets, crc, ecc, measured;
    uint32_t phy[9], alive;                           /* without pictures: the PHY's states, common then lanes; the sensor's frame counter and mode */
    uint32_t iova, waited, exposure;                  /* exposure: as in camera_expose() */
    uint32_t lines, gain;
    uint32_t lens, lens_error;                        /* where the lens is, LensNone without one; and why there is none */
    uint32_t mean[3];
    uint8_t stage[Cameras], given_up[Cameras];        /* given up: could not be made ready beside another one */
    uint32_t from[Cameras], part[Cameras];            /* the place in its settings, and in the list there; of a ready one: what starts it */
    struct camera_parked {uint32_t which, lens, error; bool up;} parked;     /* the last camera's lens, on its way to its rest */
    bool warm;                                        /* the camera in use was ready when it was wanted */
    char bars[9];                                     /* what the test picture's eight bars are: WYCGMRBK when all is right */
    bool has_picture, bus_up, module_up, clocks_up, streaming, lens_up;
    uint16_t small[CAMERA_ROWS][CAMERA_COLUMNS][3];
};

int camera_run(const struct camera_io *io, struct camera_state *s, int level);
/* A camera, running on: 30 frames a second, one for each camera_ask(). With an error everything is off again. When another one was running,
 * it takes its place, and the other one stays ready. exposure: as in camera_expose(), for the first picture; 0: a short one. */
int camera_open(const struct camera_io *io, struct camera_state *s, unsigned which, uint32_t exposure);
/* For the time between two pictures, at least 20 ms after the last call: a piece of what can wait, 15 ms at most of writing. The last camera's lens
 * goes to its rest, and beside a rear camera the other rear ones are made ready. False: there was nothing to do. */
bool camera_idle(const struct camera_io *io, struct camera_state *s);
/* No more pictures, but what is ready stays ready. */
void camera_rest(const struct camera_io *io, struct camera_state *s);
bool camera_shape(unsigned which, struct camera_shape *shape);
void camera_ask(const struct camera_io *io, struct camera_state *s, unsigned slot);     /* into this one, please */
int camera_look(const struct camera_io *io, struct camera_state *s);    /* 1: all that was asked for is there; 0: not yet; else an error */
/* In units of 6.4 us, in sixteenths of the gain, for every camera. */
int camera_expose(const struct camera_io *io, struct camera_state *s, uint32_t exposure);
/* The lens of the main and the tele camera: 0 to LensMost, and LensRest is where it is without current. One step of the way there; true: it has
 * arrived, or there is no lens that moves. camera_open() leaves it at rest, and it goes back there before its power goes off. */
enum {LensRest = 512, LensMost = 1023, LensNone = 0xffff};
bool camera_lens(const struct camera_io *io, struct camera_state *s, uint32_t to);
void camera_close(const struct camera_io *io, struct camera_state *s);
/* Only what the block with the image processor (ICP) needs, and its own clock; for IcpProbe.cpp, never beside a camera in use. Needs ops and
 * rails of the io, and the regions CameraGcc and CameraCc. */
int camera_processor_on(const struct camera_io *io, struct camera_state *s);
/* The same beside a camera that is open, whose clocks run already; and off again, before the camera closes. */
int camera_processor_join(const struct camera_io *io, struct camera_state *s);
void camera_processor_leave(const struct camera_io *io);
/* BPS and IPE at 600 instead of 300 MHz. False: a clock did not take it. */
bool camera_processor_speed(const struct camera_io *io, bool fast);
void camera_processor_off(const struct camera_io *io, struct camera_state *s);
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
