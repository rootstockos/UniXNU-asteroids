// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of package/PanelSwitch.h: c++ -std=c++17 -Wall -Werror package/tests/panel_switch_host.cpp -o /tmp/t && /tmp/t
#include "../PanelSwitch.h"
#include <stdio.h>
#include <stdlib.h>
#include <initializer_list>
static int checks;
#define CHECK(x) do { ++checks; if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// A panel whose commands fail as the bits of `fails` say, one bit per command: off is 28 then 10, on is 11 then 29, as in PanelProbe.cpp.
struct Panel {
    bool awake = true, shown = true;
    uint32_t level = 2047, fails = 0;
    int command() {const int rc = fails & 1 ? -1 : 0; fails >>= 1; return rc;}
    int power(bool on) {
        const int first = command(); if (!first) (on ? awake : shown) = on;
        const int second = command(); if (!second) (on ? shown : awake) = on;
        return first | second;
    }
    int write(uint32_t value) {const int rc = command(); if (!rc) level = value; return rc;}
    bool lit() const {return awake && shown;}
};
int main() {
    // Every pattern of failed commands over lock, wake, lock, wake: once a request is accepted, the panel shows it.
    for (uint32_t fails = 0; fails < 1u << 16; ++fails) {
        Panel panel; PanelSwitch service;
        panel.fails = fails;
        for (uint32_t level : {0u, 700u, 0u, 82u, 4095u}) {
            unsigned tries = 1;
            while (!service.set(level, [&](bool on) {return panel.power(on);}, [&](uint32_t value) {return panel.write(value);})) CHECK(++tries <= 17);
            CHECK(panel.lit() == (level != 0) && (!level || panel.level == level) && service.level == level);
        }
    }
    // A lock given up after a failure (the retries ran out): the next wake still lights the panel, also with the level from before.
    for (uint32_t fails = 1; fails < 4; ++fails) {
        Panel panel; PanelSwitch service;
        CHECK(service.set(500, [&](bool on) {return panel.power(on);}, [&](uint32_t value) {return panel.write(value);}) && service.has(500));
        panel.fails = fails;
        CHECK(!service.set(0, [&](bool on) {return panel.power(on);}, [&](uint32_t value) {return panel.write(value);}));
        CHECK(!service.has(500));
        CHECK(service.set(500, [&](bool on) {return panel.power(on);}, [&](uint32_t value) {return panel.write(value);}) && panel.lit() && panel.level == 500);
    }
    printf("%d checks\n", checks);
}
