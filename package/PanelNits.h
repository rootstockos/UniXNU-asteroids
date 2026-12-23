// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the nits iOS 27 sets the brightness in, and the panel's level (DCS 0x51, 10..4095). Integers only: the kernel includes this.
// The panel's luminance has not been measured: kPanelMaxNits stands for level 4095, and the level follows the nits in proportion. So these
// numbers set the slider's curve, not an absolute brightness. The names of the properties they go into are in AsteroidsBacklight.cpp.
#pragma once
#include <stdint.h>

constexpr uint32_t kPanelMaxLevel = 4095, kPanelMinLevel = 10;
constexpr uint32_t kPanelMinNits = 2, kPanelMidNits = 110, kPanelMaxNits = 500;
// The nits at 17 evenly spaced slider positions, signed 16.16; iOS goes straight from one to the next. nits = 2 + 498 * position^2.205:
// fine steps at the dark end, and kPanelMidNits (22 % of the range) in the middle.
constexpr int32_t kPanelSlider[17] = {
    0x00020000, 0x00031a00, 0x00071454, 0x000e6b77, 0x00196bf4, 0x00284f71,
    0x003b44dd, 0x00527418, 0x006e0000, 0x008e07ab, 0x00b2a736, 0x00dbf85c,
    0x010a12dd, 0x013d0cd0, 0x0174fadf, 0x01b1f07b, 0x01f40000,
};

// The same range once more, for iOS's mapping of the slider's nits to the panel's. The names say "product" and the values must equal the
// panel's (AsteroidsBacklight.cpp: lMid and so on), or iOS bends the curve. All are 16.16: as plain numbers 110 and 2 they read as 0.002 and
// 0 nits, and iOS then put the panel's 110 nits under every slider position (measured: 0.15 gave level 965 instead of 82).
struct PanelProduct {const char *name; int32_t nits;};
constexpr PanelProduct kPanelProduct[3] = {
    {"LmaxProduct", (int32_t)(kPanelMaxNits << 16)}, {"LmidProduct", (int32_t)(kPanelMidNits << 16)}, {"LminProduct", (int32_t)(kPanelMinNits << 16)}};

// Signed 16.16 nits to a level. Zero or less is the display going dark, and only that is level 0.
static inline uint32_t panel_level_for_nits(int32_t nits) {
    if (nits <= 0) return 0;
    const uint64_t full = (uint64_t)kPanelMaxNits << 16;
    const uint64_t level = ((uint64_t)nits * kPanelMaxLevel + full / 2) / full;
    return level < kPanelMinLevel ? kPanelMinLevel : level > kPanelMaxLevel ? kPanelMaxLevel : (uint32_t)level;
}
static inline uint32_t panel_millinits_for_level(uint32_t level) {
    return (uint32_t)((uint64_t)level * kPanelMaxNits * 1000 / kPanelMaxLevel);
}
