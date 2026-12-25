/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef CAMERA_PLUGIN_H
#define CAMERA_PLUGIN_H
/* To the unified log and, while the camera service is there, to the kernel's log ([camera-log]). */
void camera_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* CameraHooks.m: what CMCapture expects of Apple's image processor and this machine does not have. Once. */
void camera_install_hooks(void);
#endif
