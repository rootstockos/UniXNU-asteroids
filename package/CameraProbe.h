/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef CAMERA_PROBE_H
#define CAMERA_PROBE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void asteroids_camera_probe(void);
int asteroids_camera_row(unsigned index, char *out, size_t cap);
int asteroids_camera_line(char *out, size_t cap);     /* the plug-in's next message, once; 0: no more */
#ifndef KERNEL
unsigned asteroids_camera_turn(void);                 /* for the test: one round of the working mode's thread */
unsigned asteroids_camera_darken(void);               /* and of the thread that switches forgotten lights off */
#endif
#ifdef __cplusplus
}
#endif
#endif
