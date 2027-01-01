/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The cameras for iOS's capture plug-in (hal/CameraPlugIn.m), which opens the service "AppleCamera" (camera=6). Memory type 0 is
 * the frames, read-only: a frame starts at slot * step, and nobody writes to it until the next AppleCameraNext. */
#ifndef ASTEROIDS_CAMERA_SERVICE_H
#define ASTEROIDS_CAMERA_SERVICE_H
#include <stddef.h>
#include <stdint.h>
enum {
    AppleCameraStart,     /* in: which (0 ultrawide, 1 tele, 2 main, 3 front), and as AppleCameraExpose and AppleCameraFocus; out: width, height, bytes of pixels in a line, step, and the first two
                           * colours (0 red green, 1 green red, 2 green blue; + 256: upside down). RAW10. The same one again: nothing changes;
                           * another one takes its place. */
    AppleCameraStop,      /* the cameras stay ready for three more seconds */
    AppleCameraNext,      /* in: the number of the last frame, milliseconds to wait; out: slot, number, time (mach_absolute_time), exposure, and
                           * where the lens was: 0 to 1023, ASTEROIDS_CAMERA_NO_LENS without one that moves; + ASTEROIDS_CAMERA_LENS_MOVED: it
                           * moved while this picture was taken */
    AppleCameraExpose,    /* in: units of 6.4 us in sixteenths of the gain; it shows two frames later */
    AppleCameraLog,       /* in: text (structure) for the boot log */
    AppleCameraFocus = 5, /* in: where the lens shall go, 0 to 1023; 512 is its middle, where every start finds it. 128 a picture at most */
    AppleCameraDraw,      /* in: asteroids_camera_drawing (structure); out: where the picture's brightness and colour begin in memory type 1, bytes from
                           * row to row, milliseconds. Memory type 1, for reading and writing, is there only with the image processor (icp=7): the picture to draw
                           * from lies at its start. Not possible just now: another error than these, and nothing is lost. */
    AppleCameraLight,     /* in: mA for each of the two lights beside the rear cameras, and for how many milliseconds; 0: until it is changed. No camera has to
                           * run. The limits are in package/CameraLight.h; an error means that they are off now, or, for a flash too soon after another one, as they were. */
};
/* A picture in 12 bits (one value in 16), red first, black 0, without a gap between its rows; to NV12. What of it, in 1/256 of a value. With curve,
 * through hal/CameraPicture.h's picture_curve() after the first matrix. The matrices are in 1/1024, for red, green and blue; the second one's rows are
 * brightness, blue and red difference, and add in steps of 10 bits. */
struct asteroids_camera_drawing {
    uint32_t width, height, left, top, across, down, out_width, out_height, curve;
    int16_t colours[3][3], matrix[3][3], add[3], unused;
};
#define ASTEROIDS_CAMERA_DRAW_MOST 0x600000u     /* bytes of the picture to draw from */
#define ASTEROIDS_CAMERA_NO_LENS 0xffffu
#define ASTEROIDS_CAMERA_LENS_MOVED 0x10000u
#define ASTEROIDS_CAMERA_LOG_LINE 232u
#ifdef KERNEL_CAMERA
#ifdef __cplusplus
extern "C" {
#endif
/* CameraProbe.cpp. owner: who asks; the last one that started the camera has it. 0 or -errno; next: 1 when
 * no new frame came in time. */
int asteroids_camera_start(const void *owner, uint64_t which, uint64_t exposure, uint64_t focus, uint64_t out[5]);
void asteroids_camera_stop(const void *owner);
int asteroids_camera_next(const void *owner, uint64_t after, unsigned ms, uint64_t out[5]);
int asteroids_camera_expose(const void *owner, uint64_t exposure);
int asteroids_camera_focus(const void *owner, uint64_t position);
void asteroids_camera_log(const char *text, size_t length);
int asteroids_camera_draw(const void *owner, const struct asteroids_camera_drawing *ask, uint64_t out[4]);
int asteroids_camera_light(const void *owner, uint64_t ma, uint64_t ms);
void *asteroids_camera_memory(void);      /* an IOMemoryDescriptor, or null */
/* IcpProbe.cpp, or nothing (LegacyDisplayStubs.c): the image processor beside the cameras. join: a camera is open now, so it may start, on a thread of its
 * own; leave: the cameras' clocks go off as soon as this comes back. */
void asteroids_icp_join(void);
void asteroids_icp_leave(void);
int asteroids_icp_draw(const struct asteroids_camera_drawing *ask, uint64_t out[4]);
void *asteroids_icp_memory(void);         /* an IOMemoryDescriptor, or null */
/* CameraService.cpp */
void asteroids_camera_publish(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
