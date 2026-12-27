// SPDX-License-Identifier: BSD-2-Clause-Patent
// kern.wakeups: what interrupts the CPUs, how long each CPU idles, and the battery, all since boot, so that two readings show what keeps a
// resting phone busy (usability: idle-look.sh). Every count is one the drivers keep anyway; nothing is counted, asked or sent for a reading.
//   now_us T                 the time of this reading
//   idle_us, timer, ipi      one number per CPU 0-7: time idle, timer interrupts, interrupts from another CPU
//   irq ID:N ...             every device line with a count (GIC number = device tree SPI + 32)
//   battery P mV mA F        percent, voltage, current (positive: charging), flags (1 present, 2 external, 4 charging, 8 full)
//   charge uAh T             the battery's charge counter and its temperature (hundredths of a degree); -999999 and 0 no reading
//   usb mV mA L              the charger's input and its limit; -1 no reading
//   gauge N AGE              refreshes of the battery values since boot, and how long ago the last one ended, in ms (-1 never)
//   end                      missing if the text was cut
// An interrupt of a CPU that was awake counts, too: the sums are an upper limit for the wake-ups, and close to them while the CPUs idle.
#ifndef WAKE_UPS_H
#define WAKE_UPS_H
#define WAKE_UPS_TEXT 3200u
struct wake_ups {
    uint64_t now_us, idle_us[8], gauge_us;                    // gauge_us: when the last refresh ended, 0 never
    uint32_t timer[8], ipi[8];
    int32_t battery[4], charge[2], usb[3], refreshes;
};

static int wake_ups_text(const struct wake_ups *w, uint64_t (*irqs)(uint32_t id), char *text, size_t size) {
    int n = scnprintf(text, size, "now_us %llu\nidle_us", (unsigned long long)w->now_us);
    for (int c = 0; c < 8; ++c) n += scnprintf(text + n, size - (size_t)n, " %llu", (unsigned long long)w->idle_us[c]);
    n += scnprintf(text + n, size - (size_t)n, "\ntimer");
    for (int c = 0; c < 8; ++c) n += scnprintf(text + n, size - (size_t)n, " %u", w->timer[c]);
    n += scnprintf(text + n, size - (size_t)n, "\nipi");
    for (int c = 0; c < 8; ++c) n += scnprintf(text + n, size - (size_t)n, " %u", w->ipi[c]);
    n += scnprintf(text + n, size - (size_t)n, "\nirq");
    for (uint32_t id = 32; id < 1020; ++id) {
        const uint64_t count = irqs(id);
        if (count) n += scnprintf(text + n, size - (size_t)n, " %u:%llu", id, (unsigned long long)count);
    }
    n += scnprintf(text + n, size - (size_t)n, "\nbattery %d %d %d %d\ncharge %d %d\nusb %d %d %d\ngauge %d %lld\nend", w->battery[0], w->battery[1], w->battery[2],
                   w->battery[3], w->charge[0], w->charge[1], w->usb[0], w->usb[1], w->usb[2], w->refreshes,
                   w->gauge_us && w->gauge_us <= w->now_us ? (long long)((w->now_us - w->gauge_us) / 1000) : -1ll);
    return n;
}
#endif
