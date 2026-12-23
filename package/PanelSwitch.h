// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: what the brightness service has told the panel, and what it still has to. A command that fails leaves the panel in an unknown
// state: the next level above 0 then switches it on again, and does not only write a brightness to a panel that may be dark.
//
// Switching on takes sleep out, 80 ms, display on. iOS asks its display for power 170 to 260 ms before it sets the first
// brightness, so the sleep out goes out at the power request (powered()) and the 80 ms pass while iOS draws. Display on still waits for the
// brightness: until then the panel stays dark. When iOS takes the power back first, or never sets a brightness, the panel goes back to sleep.
#pragma once
#include <stdint.h>

// Milliseconds. Sleep in may not follow a sleep out within 120 (MIPI DCS); 80 before display on is the panel vendor's number. kForgotten is
// longer than the slowest switch-on seen (2.2 s).
constexpr uint32_t kPanelAwake = 80, kPanelSettle = 120, kPanelForgotten = 5000, kPanelRetry = 50, kPanelRetries = 5;

// Panel: int power(bool on), wake() (sleep out alone), show() (display on), sleep() (sleep in), write(level): 0 when it went out;
// uint64_t clock(): milliseconds; void pause(uint32_t milliseconds).
struct PanelSwitch {
    enum State : uint8_t {Off, On, Unknown, Awake};     // Awake: out of sleep by a power request, still dark
    enum Request : uint8_t {None, PowerOff, PowerOn};
    State state = On;       // the boot loader leaves the panel lit
    bool early = false, leaving = false;                // a power request's sleep out is not used yet; it is to be taken back
    bool forgot = false;                                // ... because no brightness came
    uint8_t tries = 0;
    uint32_t level = 0;     // the last level that arrived; 0 also while off
    uint64_t woke = 0, asked = 0;                       // when sleep out went out, and when iOS last asked for power
    uint32_t lead = 0, waited = 0;                      // of the last use: how long before display on that was, and what was left to wait
    // Every sleep out sent ahead ends as one of used, back (iOS took the request back), forgotten (no brightness came) or failed.
    struct {uint32_t sent, used, back, forgotten, failed;} count = {};

    // Whether the panel shows this level for all we know; after a failed switch it does not, also not the level it had before.
    bool has(uint32_t value) const {return state == (value ? On : Off) && level == value;}

    // True when the panel now has this level; false: ask again.
    template <typename Panel> bool set(uint32_t value, Panel &&panel) {
        const State want = value ? On : Off;
        if (state == Awake) {
            if (!value) {level = 0; return true;}       // dark already: a fade may begin at 0, only the power request takes the panel back
            const uint64_t passed = panel.clock() - woke;
            waited = passed < kPanelAwake ? kPanelAwake - (uint32_t)passed : 0;
            lead = (uint32_t)passed + waited;
            if (waited) panel.pause(waited);
            early = leaving = false;
            state = panel.show() ? Unknown : On;
            ++(state == On ? count.used : count.failed);
            if (state != On) return false;
        } else if (state != want) {
            if (early) ++count.failed;                  // its sleep out had not gone out, or its sleep in
            early = leaving = false;
            state = panel.power(value != 0) ? Unknown : want;
            if (state != want) return false;
        }
        if (value && panel.write(value)) return false;
        level = value;
        return true;
    }

    // A power request of iOS, or None when the time asked for is over. Returns in how many milliseconds to call again, 0 for not at all.
    template <typename Panel> uint32_t powered(Request request, Panel &&panel) {
        if (request == PowerOn) {
            leaving = false;
            if (state == Off) {
                early = true;
                forgot = false;
                tries = 0;
                ++count.sent;
                state = panel.wake() ? Unknown : Awake;
                woke = panel.clock();
            }
            asked = panel.clock();
        } else if (request == PowerOff) {
            leaving = early;
        }
        if (!early) return 0;
        const uint64_t now = panel.clock(), since = leaving ? woke : asked;
        const uint32_t due = leaving ? kPanelSettle : kPanelForgotten;
        if (now - since < due) return due - (uint32_t)(now - since);
        if (!leaving) forgot = true;
        if (panel.sleep()) {                            // also after a sleep out that failed: it may have arrived
            leaving = true;
            state = Unknown;
            if (++tries <= kPanelRetries) return kPanelRetry;
            ++count.failed;
        } else {
            state = Off;
            ++(forgot ? count.forgotten : count.back);
        }
        early = leaving = false;
        return 0;
    }
};
