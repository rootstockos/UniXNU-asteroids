/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What the picture processor does with an asteroids_camera_drawing, as far as it is known from the phone (docs/camera.md), for the tests of the plug-in: the nearest
 * window of 2x2, the first matrix, the curve in 64 steps, the second matrix. at: memory type 1. */
#include "../CameraService.h"
#include <dispatch/dispatch.h>
static __attribute__((unused)) int processor_model(uint8_t *at, const struct asteroids_camera_drawing *a, uint64_t out[4]) {
    const uint32_t stride = (a->out_width + 63) & ~63u, first = ASTEROIDS_CAMERA_DRAW_MOST, second = first + ((stride * a->out_height + 4095) & ~4095u);
    if (a->width * a->height * 2 > first || a->across * 4 < a->out_width << 8 || a->down * 4 < a->out_height << 8 || (a->across < a->out_width << 8 && a->down > a->out_height << 8) || (a->across > a->out_width << 8 && a->down < a->out_height << 8) || a->left + a->across > a->width << 8 || a->top + a->down > a->height << 8 ||
        a->across > a->out_width << 11 || (a->out_width | a->out_height) & 1) return -22;
    uint16_t table[1024], *curve = table;
    picture_curve(curve);
    const uint16_t *in = (const uint16_t *)(const void *)at;
    dispatch_apply((a->out_height + 15) / 16, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^(size_t part) {
    for (uint32_t y = 16 * (uint32_t)part; y < 16 * (uint32_t)part + 16 && y < a->out_height; y++) for (uint32_t x = 0; x < a->out_width; x++) {
        float px = ((float)a->left + ((float)x + .5f) * (float)a->across / (float)a->out_width) / 256 - 1, py = ((float)a->top + ((float)y + .5f) * (float)a->down / (float)a->out_height) / 256 - 1;
        const uint32_t c = px < 0 ? 0 : (uint32_t)(px + .5f), r = py < 0 ? 0 : (uint32_t)(py + .5f), cc = c + 2 > a->width ? a->width - 2 : c, rr = r + 2 > a->height ? a->height - 2 : r;
        int v[3], w[3], n[3] = { 0, 0, 0 };
        for (uint32_t i = 0; i < 2; i++) for (uint32_t k = 0; k < 2; k++) n[((rr + i) & 1) + ((cc + k) & 1)] += in[(size_t)(rr + i) * a->width + cc + k];
        n[1] /= 2;
        for (int i = 0; i < 3; i++) {
            v[i] = (n[0] * a->colours[i][0] + n[1] * a->colours[i][1] + n[2] * a->colours[i][2]) / 4096;
            v[i] = v[i] < 0 ? 0 : v[i] > 1023 ? 1023 : v[i];
            if (a->curve) { const int k = v[i] / 16, f = v[i] % 16, p = curve[k * 16], q = curve[k == 63 ? 1023 : k * 16 + 16]; v[i] = p + (q - p) * f / 16; }
        }
        for (int i = 0; i < 3; i++) {
            w[i] = a->add[i] + (v[0] * a->matrix[i][0] + v[1] * a->matrix[i][1] + v[2] * a->matrix[i][2]) / 1024;
            w[i] = w[i] < 0 ? 0 : w[i] > 1020 ? 1020 : w[i];
        }
        at[first + y * stride + x] = (uint8_t)(w[0] >> 2);
        if (!((x | y) & 1)) for (uint32_t i = 0; i < 2; i++) at[second + y / 2 * stride + x + i] = (uint8_t)(w[1 + i] >> 2);
    }
    });
    out[0] = first, out[1] = second, out[2] = stride, out[3] = 4;
    return 0;
}
