// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: what the brightness service has told the panel, and what it still has to. A command that fails leaves the panel in an unknown
// state: the next level above 0 then switches it on again, and does not only write a brightness to a panel that may be dark.
#pragma once
#include <stdint.h>

struct PanelSwitch {
    enum State : uint8_t {Off, On, Unknown};
    State state = On;       // the boot loader leaves the panel lit
    uint32_t level = 0;     // the last level that arrived; 0 also while off
    // Whether the panel shows this level for all we know; after a failed switch it does not, also not the level it had before.
    bool has(uint32_t value) const {return state == (value ? On : Off) && level == value;}
    // power(on) and write(level) return 0 when the command went out. True when the panel now has this level; false: ask again.
    template <typename Power, typename Write> bool set(uint32_t value, Power power, Write write) {
        const State want = value ? On : Off;
        if (state != want) {
            state = power(value != 0) ? Unknown : want;
            if (state != want) return false;
        }
        if (value && write(value)) return false;
        level = value;
        return true;
    }
};
