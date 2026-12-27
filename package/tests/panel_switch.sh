#!/bin/sh
# Host test of PanelSwitch.h: the panel's own timing rules hold in every order of iOS's requests, also with commands that fail.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
build() { ${CXX:-c++} -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=undefined,address -I"$out" -o "$out/panel_switch" panel_switch_host.cpp; }
cp ../PanelSwitch.h "$out/"; build; "$out/panel_switch"
plant() {   # NAME SED: a copy with this one change has to fail
    sed "$2" ../PanelSwitch.h > "$out/PanelSwitch.h"
    if cmp -s ../PanelSwitch.h "$out/PanelSwitch.h"; then echo "$1: nothing was changed"; exit 1; fi
    build; if "$out/panel_switch" > "$out/said" 2>&1; then echo "$1: the test does not see it"; exit 1; fi
}
plant shows-too-early 's/if (waited) panel.pause(waited);//'
plant sleeps-too-early 's/kPanelSettle = 120/kPanelSettle = 80/'
plant ignores-the-cancel 's/leaving = early;/leaving = false;/'
plant never-forgets 's/if (!early) return 0;/if (!early || !leaving) return 0;/'
plant wakes-a-lit-panel 's/if (state == Off) {/if (state != Awake) {/'
plant forgets-the-second-request 's/            leaving = false;$/            ;/'
plant level-0-ends-it 's/if (!value) {level = 0; return true;}/if (!value) {state = Off; early = false; return true;}/'
plant one-try 's/if (++tries <= kPanelRetries) return kPanelRetry;//'
plant counts-wrong 's/if (early) ++count.failed; .*$//'
echo "panel switch: ok, and nine planted mistakes are seen"
