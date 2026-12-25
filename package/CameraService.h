/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The ultrawide camera for iOS's capture plug-in (hal/CameraPlugIn.m), which opens the service "AppleCamera" (camera=6). Memory type 0 is
 * the frames, read-only: a frame starts at slot * step, and nobody writes to it until the next AppleCameraNext. */
#ifndef ASTEROIDS_CAMERA_SERVICE_H
#define ASTEROIDS_CAMERA_SERVICE_H
#include <stddef.h>
#include <stdint.h>
enum {
    AppleCameraStart,     /* out: width, height, bytes of a line, step. RAW10, red first. Again: nothing changes. */
    AppleCameraStop,
    AppleCameraNext,      /* in: the number of the last frame, milliseconds to wait; out: slot, number, time (mach_absolute_time), exposure */
    AppleCameraExpose,    /* in: lines of 6.4 us in sixteenths of the gain; it shows two frames later */
    AppleCameraLog,       /* in: text (structure) for the boot log */
};
#define ASTEROIDS_CAMERA_LOG_LINE 232u
#ifdef KERNEL_CAMERA
#ifdef __cplusplus
extern "C" {
#endif
/* CameraProbe.cpp. owner: who asks; the last one that started the camera has it. 0 or -errno; next: 1 when
 * no new frame came in time. */
int asteroids_camera_start(const void *owner);
void asteroids_camera_stop(const void *owner);
int asteroids_camera_next(const void *owner, uint64_t after, unsigned ms, uint64_t out[4]);
int asteroids_camera_expose(const void *owner, uint64_t exposure);
void asteroids_camera_log(const char *text, size_t length);
void *asteroids_camera_memory(void);      /* an IOMemoryDescriptor, or null */
/* CameraService.cpp */
void asteroids_camera_publish(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
