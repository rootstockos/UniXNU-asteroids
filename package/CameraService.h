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
    AppleCameraFocus,     /* in: where the lens shall go, 0 to 1023; 512 is its middle, where every start finds it. 128 a picture at most */
};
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
void *asteroids_camera_memory(void);      /* an IOMemoryDescriptor, or null */
/* CameraService.cpp */
void asteroids_camera_publish(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
