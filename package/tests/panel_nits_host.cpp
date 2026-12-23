// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/PanelNits.h: c++ -std=c++17 -Wall -Werror package/tests/panel_nits_host.cpp -o /tmp/t && /tmp/t
#include "../PanelNits.h"
#include <stdio.h>
#include <stdlib.h>
static int checks;
#define CHECK(x) do { ++checks; if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// iOS's own way from a slider position to nits (CoreBrightness 24A446, _DisplaySliderToLogicalBrightnessInternal).
static int32_t slider(double position) {
    const double at = position * 16;
    const unsigned i = (unsigned)at;
    return i >= 16 ? kPanelSlider[16] : (int32_t)(kPanelSlider[i] + (kPanelSlider[i + 1] - kPanelSlider[i]) * (at - i));
}
// And from there to the nits it sends (24A446): BrightnessControl reads the three product values as 16.16, the panel's middle from
// backlight-calibration-parameters and its ends from BrightnessMilliNits; CoreBrightness then maps each half of the range in a straight line.
static uint32_t shown_level(double position, const int32_t product[3]) {
    const double s = slider(position) / 65536.0, max = product[0] / 65536.0, mid = product[1] / 65536.0, min = product[2] / 65536.0;
    const double nits = s >= mid ? kPanelMidNits + (double)(kPanelMaxNits - kPanelMidNits) / (max - mid) * (s - mid)
                                 : kPanelMinNits + (double)(kPanelMidNits - kPanelMinNits) / (mid - min) * (s - min);
    return panel_level_for_nits((int32_t)(nits * 65536));
}
int main() {
    CHECK(kPanelSlider[0] == (int32_t)(kPanelMinNits << 16) && kPanelSlider[8] == (int32_t)(kPanelMidNits << 16) && kPanelSlider[16] == (int32_t)(kPanelMaxNits << 16));
    // Off is only zero or less; the smallest step above it is the panel's minimum.
    CHECK(panel_level_for_nits(0) == 0 && panel_level_for_nits(-1) == 0 && panel_level_for_nits(INT32_MIN) == 0);
    CHECK(panel_level_for_nits(1) == kPanelMinLevel);
    CHECK(panel_level_for_nits(kPanelMaxNits << 16) == kPanelMaxLevel && panel_level_for_nits(INT32_MAX) == kPanelMaxLevel);
    uint32_t last = 0;
    for (int64_t nits = 1; nits <= INT32_MAX; nits += 997) {
        const uint32_t level = panel_level_for_nits((int32_t)nits);
        CHECK(level >= kPanelMinLevel && level <= kPanelMaxLevel && level >= last);
        last = level;
    }
    last = 0;
    for (int i = 0; i <= 1000; ++i) {
        const uint32_t level = panel_level_for_nits(slider(i / 1000.0));
        CHECK(level >= kPanelMinLevel && level >= last && (!last || level - last <= 12));   // no jump anywhere on the slider
        last = level;
    }
    for (uint32_t level = kPanelMinLevel; level <= kPanelMaxLevel; ++level) {
        const uint32_t back = panel_level_for_nits((int32_t)(((uint64_t)panel_millinits_for_level(level) << 16) / 1000));
        CHECK(back <= level && level - back <= 1);
    }
    // The model gives what the phone showed when the middle and the minimum were published as plain numbers (SCAN3-390)...
    const int32_t before[3] = {(int32_t)(kPanelMaxNits << 16), (int32_t)kPanelMidNits, (int32_t)kPanelMinNits};
    CHECK(shown_level(0.15, before) == 965 && shown_level(0.3, before) == 1139 && shown_level(0.5, before) == 1604);
    // ...and with what is published now, every slider position arrives as it left.
    const int32_t now[3] = {kPanelProduct[0].nits, kPanelProduct[1].nits, kPanelProduct[2].nits};
    CHECK(shown_level(0.15, now) == 82 && shown_level(0.3, now) == 306 && shown_level(0.5, now) == 901 && shown_level(0, now) == 16 && shown_level(1, now) == kPanelMaxLevel);
    for (int i = 0; i <= 1000; ++i) {
        const int32_t off = (int32_t)shown_level(i / 1000.0, now) - (int32_t)panel_level_for_nits(slider(i / 1000.0));
        CHECK(off >= -1 && off <= 1);
    }
    const double shown[] = {0.0, 0.1, 0.15, 0.25, 0.334, 0.5, 0.75, 1.0};
    for (double p : shown) printf("slider %.3f: %.1f nits, level %u\n", p, slider(p) / 65536.0, panel_level_for_nits(slider(p)));
    printf("%d checks\n", checks);
}
