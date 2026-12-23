// SPDX-License-Identifier: MIT
// WpssProbe.cpp's second try after a failed first start (wpss_retry.sh cuts startAgain out) against a pretended recovery.
#include <cstdint>
#include <cstdio>
enum Stage {StSmp2p = 3, StLoadState = 4, StRails = 5, StStarted = 6, StReady = 7, StGlink = 8};
static int32_t native_wpss_stats[16], asteroids_wpss_dump[4], asteroids_wpss_restart[4], asteroids_wpss_restart_step;
static unsigned gRestart;
static uint64_t gFatalAt;
static int tries, works;
static uint64_t mach_absolute_time() {return 1000;}
static void IOLog(const char *, ...) {}
static void restartAfterFatal() {   // what the real one leaves behind
    ++tries;
    if (asteroids_wpss_dump[0] != 3 || gFatalAt != 1000) tries = 100;
    asteroids_wpss_restart[0]++; asteroids_wpss_restart_step = works ? 9 : 7; asteroids_wpss_restart[2] = works ? 0 : -StReady;
    if (works) {asteroids_wpss_restart[1]++; native_wpss_stats[0] = StReady; asteroids_wpss_dump[0] = 0;}
    else {native_wpss_stats[0] = -StReady; native_wpss_stats[1] = -60;}
}
#include "again.inc"
int main() {
    static const struct {const char *name; int32_t step, error; unsigned allowed; int works, tries; bool up;} cases[] = {
        {"not ready in time, then ready", StReady, -60, 1, 1, 1, true}, {"crashed at once, then ready", StReady, -5, 1, 1, 1, true},
        {"twice not ready: no third try", StReady, -60, 1, 0, 1, false}, {"load state refused", StLoadState, -110, 1, 1, 1, true},
        {"rails refused", StRails, -110, 1, 1, 1, true}, {"image refused", StStarted, -4, 1, 1, 1, true},
        {"no image", StStarted, -1, 1, 1, 0, false}, {"no SMP2P", StSmp2p, -114, 1, 1, 0, false}, {"switched off (wifi-restart=0)", StReady, -60, 0, 1, 0, false},
    };
    int failed = 0;
    for (const auto &c : cases) {
        for (int i = 0; i < 4; ++i) asteroids_wpss_dump[i] = asteroids_wpss_restart[i] = 0;
        asteroids_wpss_restart_step = 0; gFatalAt = 0; tries = 0; works = c.works; gRestart = c.allowed;
        native_wpss_stats[0] = -c.step; native_wpss_stats[1] = c.error;
        const bool up = startAgain();
        bool ok = up == c.up && tries == c.tries;
        if (up) ok = ok && native_wpss_stats[0] == StReady && native_wpss_stats[1] == c.error && !asteroids_wpss_restart[0] && !asteroids_wpss_restart[1] && !asteroids_wpss_restart_step;
        else ok = ok && native_wpss_stats[0] < 0;
        if (!ok) {++failed; std::printf("wpss retry: FAILED: %s\n", c.name);}
    }
    if (!failed) std::puts("wpss retry: ok");
    return failed != 0;
}
