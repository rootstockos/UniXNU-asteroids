// The text of kern.wakeups (../WakeUps.h).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
static int scnprintf(char *text, size_t size, const char *format, ...) {      // the kernel's: what was written, not what was wanted
    if (!size) return 0;
    va_list a; va_start(a, format); const int n = vsnprintf(text, size, format, a); va_end(a);
    return n >= (int)size ? (int)size - 1 : n;
}
#include "../WakeUps.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "wake_ups_host.c:%d: %s\n%s\n", __LINE__, #x, text); exit(1); } } while (0)
static uint64_t some(uint32_t id) { return id == 32 ? 7 : id == 332 ? 5000000000ull : id == 1019 ? 1 : 0; }
static uint64_t none(uint32_t id) { (void)id; return 0; }
static uint64_t slots(uint32_t id) { return id >= 1020 - 64 && id < 1020 ? UINT64_MAX : 0; }      // more lines than ArmCpu has places for
int main(void) {
    static char text[WAKE_UPS_TEXT];
    struct wake_ups w = {.now_us = 90000000, .gauge_us = 78500000, .battery = {57, 3912, -431, 1}, .charge = {2994210, 3650}, .usb = {5012, 0, -1}, .refreshes = 9};
    for (int c = 0; c < 8; ++c) { w.idle_us[c] = 80000000 + (uint64_t)c; w.timer[c] = 100 + (uint32_t)c; w.ipi[c] = 200 + (uint32_t)c; }
    CHECK(wake_ups_text(&w, some, text, sizeof text) == (int)strlen(text));
    CHECK(!strcmp(text, "now_us 90000000\nidle_us 80000000 80000001 80000002 80000003 80000004 80000005 80000006 80000007\n"
                        "timer 100 101 102 103 104 105 106 107\nipi 200 201 202 203 204 205 206 207\nirq 32:7 332:5000000000 1019:1\n"
                        "battery 57 3912 -431 1\ncharge 2994210 3650\nusb 5012 0 -1\ngauge 9 11500\nend"));
    w.gauge_us = 0; wake_ups_text(&w, none, text, sizeof text);
    CHECK(strstr(text, "\nirq\nbattery ") && strstr(text, "\ngauge 9 -1\nend"));
    w.gauge_us = w.now_us + 1; wake_ups_text(&w, none, text, sizeof text);                    // a refresh that ended while this was read
    CHECK(strstr(text, "\ngauge 9 -1\nend"));
    memset(&w, 0xff, sizeof w);                                                               // the longest numbers fit
    for (int i = 0; i < 4; ++i) w.battery[i] = INT32_MIN;
    w.charge[0] = w.charge[1] = INT32_MIN;
    for (int i = 0; i < 3; ++i) w.usb[i] = INT32_MIN;
    w.refreshes = INT32_MIN; w.gauge_us = 1;
    const int n = wake_ups_text(&w, slots, text, sizeof text);
    CHECK(n == (int)strlen(text) && n < (int)sizeof text - 1 && !strcmp(text + n - 4, "\nend"));
    char small[60]; memset(small, 'x', sizeof small);                                         // too small a buffer: cut, not passed
    CHECK(wake_ups_text(&w, slots, small, sizeof small - 1) == 58 && small[58] == 0 && small[59] == 'x');
    printf("wake-ups: ok (longest %d of %zu bytes)\n", n, sizeof text);
    return 0;
}
