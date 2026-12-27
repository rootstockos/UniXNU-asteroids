// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PanelSwitch.h (panel_switch.sh): a panel that checks its own rules, driven as AsteroidsBacklight.cpp's work loop drives it.
#include "PanelSwitch.h"
#include <stdio.h>
#include <stdlib.h>
#include <initializer_list>
static long checks;
static const char *order = "";
#define CHECK(x) do { ++checks; if (!(x)) { printf("line %d: %s %s\n", __LINE__, #x, order); exit(1); } } while (0)

// Commands fail as the bits of `fails` say, one bit per command: then the panel did not get them. `full` counts switch-ons the old way.
struct Panel {
    bool awake = true, shown = true;
    uint32_t level = 2047, fails = 0;
    uint64_t time = 1000, out = 0, in = 0;
    unsigned full = 0, commands = 0;
    uint64_t lit_at = 0;
    bool goes() {++commands; const bool ok = !(fails & 1); fails >>= 1; return ok;}
    int sleep_out() {
        if (!goes()) return -1;
        if (!awake) {CHECK(time >= in + 120); out = time;}
        awake = true;
        return 0;
    }
    int display_on() {
        if (!goes()) return -1;
        CHECK(!awake || time >= out + 80);
        if (!shown) lit_at = time;
        shown = true;
        return 0;
    }
    int sleep_in() {
        if (!goes()) return -1;
        CHECK(!awake || time >= out + 120);
        if (awake) in = time;
        awake = false;
        return 0;
    }
    int display_off() {if (!goes()) return -1; shown = false; return 0;}
    // PanelProbe.cpp
    int power(bool on) {
        full += on;
        int rc = on ? sleep_out() : display_off();
        time += on ? 80 : 120;
        rc |= on ? display_on() : sleep_in();
        time += on ? 10 : 120;
        return rc;
    }
    int wake() {return sleep_out();}
    int show() {const int rc = display_on(); time += 10; return rc;}
    int sleep() {const int rc = sleep_in(); time += 120; return rc;}
    int write(uint32_t value) {if (!goes()) return -1; level = value; return 0;}
    uint64_t clock() const {return time;}
    void pause(uint32_t milliseconds) {time += milliseconds;}
    bool lit() const {return awake && shown;}
};

// The work loop: a request that arrives while it is busy waits, and only the newest of each kind is kept.
struct Loop {
    Panel panel;
    PanelSwitch service;
    PanelSwitch::Request power = PanelSwitch::None;
    int64_t goal = -1;
    uint64_t power_at = 0, retry_at = 0;
    uint32_t wanted = 2047;
    unsigned retries = 0;
    bool level_first = false;
    Loop() {service.level = 2047;}
    void run_power() {
        const PanelSwitch::Request taken = power;
        power = PanelSwitch::None;
        power_at = 0;
        const uint32_t again = service.powered(taken, panel);
        CHECK(again <= kPanelForgotten);
        counted();
        if (again) power_at = panel.time + again;
    }
    void counted() const {
        const auto &c = service.count;
        CHECK(c.sent == c.used + c.back + c.forgotten + c.failed + service.early);
    }
    void run_level() {
        if (goal >= 0) {wanted = (uint32_t)goal; goal = -1; retries = 0;}
        retry_at = 0;
        const bool done = service.has(wanted) || service.set(wanted, panel);
        counted();
        if (!done && ++retries <= 5) retry_at = panel.time + 50;
    }
    void settle() {
        for (;;) {
            const bool p = power != PanelSwitch::None || (power_at && power_at <= panel.time);
            const bool l = goal >= 0 || (retry_at && retry_at <= panel.time);
            if (!p && !l) return;
            if (l && (level_first || !p)) run_level(); else run_power();
        }
    }
    void until(uint64_t end) {
        settle();
        for (;;) {
            uint64_t next = power_at;
            if (retry_at && (!next || retry_at < next)) next = retry_at;
            if (!next || next > end) break;
            if (panel.time < next) panel.time = next;
            settle();
        }
        if (panel.time < end) panel.time = end;
    }
};
enum Event {On, Out, Dark, Bright, kEvents};
static void send(Loop &loop, unsigned event) {
    if (event == On || event == Out) loop.power = event == On ? PanelSwitch::PowerOn : PanelSwitch::PowerOff;
    else loop.goal = event == Bright ? 500 : 0;
}

int main() {
    // Every pattern of failed commands over lock, wake, lock, wake without power requests: once a level is accepted, the panel shows it.
    for (uint32_t fails = 0; fails < 1u << 16; ++fails) {
        Panel panel; PanelSwitch service;
        panel.fails = fails;
        for (uint32_t level : {0u, 700u, 0u, 82u, 4095u}) {
            unsigned tries = 1;
            while (!service.set(level, panel)) CHECK(++tries <= 17);
            CHECK(panel.lit() == (level != 0) && (!level || panel.level == level) && service.level == level);
        }
    }
    // A lock given up after a failure (the retries ran out): the next wake still lights the panel, also with the level from before.
    for (uint32_t fails = 1; fails < 4; ++fails) {
        Panel panel; PanelSwitch service;
        CHECK(service.set(500, panel) && service.has(500));
        panel.fails = fails;
        CHECK(!service.set(0, panel) && !service.has(500));
        CHECK(service.set(500, panel) && panel.lit() && panel.level == 500);
    }
    // iOS's own order, with the first brightness after `gap`: lit at once from 80 ms on, never earlier than the panel allows, one sleep out.
    for (uint32_t gap = 0; gap <= 400; ++gap) for (bool zero : {false, true}) {
        Loop loop;
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        CHECK(!loop.panel.awake && !loop.panel.shown);
        const uint64_t asked = loop.panel.time;
        const unsigned before = loop.panel.commands;
        loop.power = PanelSwitch::PowerOn; loop.until(asked + gap / 2);
        CHECK(loop.panel.awake && !loop.panel.shown);
        if (zero) loop.goal = 0;                        // a fade that begins at 0
        loop.until(asked + gap);
        CHECK(!loop.panel.shown);
        loop.goal = 500; loop.settle();
        CHECK(loop.panel.lit() && loop.panel.level == 500 && !loop.panel.full && loop.panel.commands == before + 3);
        CHECK(loop.panel.lit_at == asked + (gap < 80 ? 80 : gap) && loop.service.lead == loop.panel.lit_at - asked);
        loop.until(asked + 20000);
        CHECK(loop.panel.lit() && loop.panel.commands == before + 3 && loop.service.count.used == 1);
    }
    // At the start the panel is lit: a power request then sends nothing. And one that nobody follows ends in sleep, once.
    {
        Loop loop;
        const unsigned before = loop.panel.commands;
        loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 20000);
        CHECK(loop.panel.lit() && loop.panel.commands == before);
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 4900);
        CHECK(loop.panel.awake && !loop.panel.shown);
        const unsigned awake = loop.panel.commands;
        loop.until(loop.panel.time + 20000);
        CHECK(!loop.panel.awake && !loop.panel.shown && loop.panel.commands == awake + 1);
        CHECK(loop.service.count.forgotten == 1 && !loop.service.count.back);
    }
    // A request taken back and made again: before the panel is back asleep its first sleep out still counts, after that there is a new one.
    for (uint32_t gap = 1; gap < 400; ++gap) {
        Loop loop;
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        const uint64_t asked = loop.panel.time;
        const unsigned before = loop.panel.commands;
        loop.power = PanelSwitch::PowerOn; loop.until(asked + 1);
        loop.power = PanelSwitch::PowerOff; loop.until(asked + gap);
        loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 200);
        loop.goal = 500; loop.settle();
        CHECK(loop.panel.lit() && !loop.panel.full && loop.panel.commands == before + (gap < 120 ? 3 : 5));
    }
    // Going back to sleep is tried again: up to five commands that fail, then it has to have worked.
    for (uint32_t fails = 1; fails < 1u << 5; ++fails) {
        Loop loop;
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 200);
        loop.panel.fails = fails;
        loop.power = PanelSwitch::PowerOff; loop.until(loop.panel.time + 3000);
        CHECK(!loop.panel.awake && !loop.panel.shown && !loop.service.early && loop.service.count.back == 1 && !loop.service.count.forgotten);
    }
    // Every order of four requests, with gaps on both sides of each time that counts, starting lit and starting dark.
    static const uint32_t gaps[] = {0, 40, 79, 100, 125, 300, 5100};
    constexpr unsigned kGaps = sizeof gaps / sizeof *gaps, kChoices = kEvents * kGaps, kLength = 4;
    unsigned total = 1;
    for (unsigned i = 0; i < kLength; ++i) total *= kChoices;
    for (unsigned n = 0; n < total; ++n) for (unsigned start = 0; start < 4; ++start) {
        Loop loop;
        loop.level_first = start & 1;
        char text[96]; unsigned at = 0;
        if (start & 2) {loop.goal = 0; loop.until(loop.panel.time + 1000);}
        bool bright = !(start & 2);
        unsigned rest = n;
        for (unsigned i = 0; i < kLength; ++i, rest /= kChoices) {
            const unsigned event = rest % kChoices / kGaps, gap = gaps[rest % kGaps];
            at += (unsigned)snprintf(text + at, sizeof text - at, "%s+%u ", (const char *[]){"on", "off", "dark", "bright"}[event], gap);
            order = text;
            send(loop, event);
            if (event >= Dark) bright = event == Bright;
            loop.until(loop.panel.time + gap);
            CHECK(!loop.panel.shown || loop.service.state == PanelSwitch::On);
        }
        const bool taken_back = rest == 0 && (n / (total / kChoices)) / kGaps == Out;
        // The panel rests as iOS left it, within the time a power request may stay unused; at once when that was taken back.
        loop.until(loop.panel.time + (taken_back ? 500 : 6000));
        CHECK(loop.panel.lit() == bright && loop.panel.shown == bright && loop.panel.awake == bright);
        CHECK(!bright || loop.panel.level == loop.wanted);
        CHECK(!loop.service.early && !loop.service.leaving);
        // And the next switch-on works, with and without a power request before it.
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        CHECK(!loop.panel.awake);
        if (n & 1) {loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 200);}
        loop.goal = 500; loop.settle();
        CHECK(loop.panel.lit() && loop.panel.level == 500);
    }
    // Every order of three requests with every pattern of up to seven failed commands: a brightness that iOS asks for is shown in the end.
    static const uint32_t few[] = {30, 130, 5100};
    for (unsigned n = 0; n < 12 * 12 * 12; ++n) for (uint32_t fails = 1; fails < 1u << 7; ++fails) {
        Loop loop;
        loop.goal = 0; loop.until(loop.panel.time + 1000);
        loop.panel.fails = fails;
        bool bright = false;
        char text[96]; unsigned at = (unsigned)snprintf(text, sizeof text, "fails %x: ", fails);
        for (unsigned i = 0, rest = n; i < 3; ++i, rest /= 12) {
            const unsigned event = rest % 12 / 3;
            at += (unsigned)snprintf(text + at, sizeof text - at, "%s+%u ", (const char *[]){"on", "off", "dark", "bright"}[event], few[rest % 3]);
            order = text;
            send(loop, event);
            if (event >= Dark) bright = event == Bright;
            loop.until(loop.panel.time + few[rest % 3]);
        }
        loop.until(loop.panel.time + 8000);
        CHECK(!loop.service.early);
        if (loop.service.has(loop.wanted)) CHECK(loop.panel.lit() == bright);
        loop.panel.fails = 0;
        loop.power = PanelSwitch::PowerOn; loop.until(loop.panel.time + 200);
        loop.goal = 500; loop.settle();
        CHECK(loop.panel.lit() && loop.panel.level == 500);
    }
    printf("%ld checks\n", checks);
}
