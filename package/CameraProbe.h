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
#ifdef __cplusplus
}
#endif
#endif
