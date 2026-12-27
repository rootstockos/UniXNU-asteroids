#!/bin/sh
# Host tests of the live access tools.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
# "set -e" passes over a failure on the left of && and over every "! command": one command a line, and refused for what must fail.
refused() { got=0; "$@" || got=$?; if [ $got = 0 ] || [ $got -ge 126 ]; then echo "should have been refused, ended with $got: $*"; exit 1; fi; }
sed -n '/^static int new_text(/,/^}/p' ../LiveTool.m > "$out/new_text.inc"
${CC:-cc} -Wall -Wextra -I"$out" -o "$out/new_text" new_text_host.c
"$out/new_text"
${CC:-cc} -Wall -Wextra -fsanitize=undefined,address -o "$out/bench_host" bench_host.c
"$out/bench_host"
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined,address -o "$out/counters_host" thread_counters_host.c
"$out/counters_host"
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined,address -o "$out/touch_log" touch_log_host.c
"$out/touch_log"
if command -v qemu-system-aarch64 > /dev/null && command -v ld.lld > /dev/null; then thread_counters_el1/run.sh; else echo "thread counters at EL1: not run here (needs qemu-system-aarch64, ld.lld)"; fi
if [ -n "${XNU_SOURCE-}" ]; then clock/run.sh "$XNU_SOURCE/bsd/kern/kern_exec.c" "$PWD/../../../drivers/ArmDTPlatform/ArmDTPlatform.cpp"; else echo "saved clock: not run here (needs XNU_SOURCE, the patched kernel source)"; fi
${CXX:-c++} -std=c++17 -O1 -Wall -Wextra -fsanitize=undefined,address -o "$out/dcvs_host" dcvs_host.cpp
"$out/dcvs_host"
sed 's/volatile uint32_t \*/Reg */g' ../../BootResetCore.h > "$out/BootResetCoreModel.h"
${CXX:-c++} -std=c++17 -Wall -Wextra -fsanitize=undefined,address -I"$out" -o "$out/boot_reset_host" boot_reset_host.cpp
"$out/boot_reset_host"
sed -n '/^enum {GunyahWdtControl/,/^\/\/ Writes "bootloader"/p' ../../BootReset.c | sed 's/__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f))/f = 1000000/' > "$out/watchdog.inc"
sed -n '/^extern int boot_reset_watchdog_taken/p; /^static void uke_gunyah_wdt_pet_thread/,/^}/p; /^static int uke_gunyah_wdt_started/,/^}/p' ../../BootWatchdogPolicy.c > "$out/pet.inc"
sed -n '/^#define START_GUARD_PRIORITY/,/^\/\/ end of the start guard/p' ../../BenchProbe.c > "$out/guard.inc"
sed -n '/^void boot_lab_early/,/^}/p' ../../BenchProbe.c > "$out/early.inc"
${CC:-cc} -Wall -Wextra -Werror -fsanitize=undefined,address -I"$out" -o "$out/watchdog_host" watchdog_host.c -lpthread
"$out/watchdog_host"
sed -n '/^static const char policy_head/,/^volatile int sheng_watchdog_policy_status/p; /^static const char lite_kept_for_addon/p; /^static int append_job/,/^}/p; /^static int sheng_boot_setup_reset/,/^}/p; /^int sheng_boot_watchdog_policy/,/^}/p' ../../BootWatchdogPolicy.c > "$out/policy.inc"
${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -Wno-misleading-indentation -fsanitize=undefined,address -I"$out" -o "$out/policy_host" policy_host.c
"$out/policy_host"
if [ "$(uname)" = Darwin ]; then   # the phone program against a pretended kernel and screen
    ${CC:-cc} -Wall -Wextra -Werror -fobjc-arc -fsanitize=undefined,address -o "$out/labapp" labapp_host.m -framework Foundation
    "$out/labapp" "$out/phone" 2> "$out/said" || { tail -n 5 "$out/said"; exit 1; }
    ${CC:-cc} -Wall -Wextra -Werror -fobjc-arc -include reboot_standin.h -I../.. -I. -o "$out/live" ../LiveTool.m -framework Foundation -framework CoreGraphics -framework ImageIO -framework IOSurface
    echo 'static const char *const kCommands[][2] = {{"live", "x"}};' > "$out/live_commands.h"
    ${CC:-cc} -Wall -Wextra -Werror -Wno-unused-function -I"$out" -DSTATE="\"$out\"" -o "$out/live_access" live_access_host.c
    "$out/live_access"
    [ "$(GUARD=1 "$out/live" start-guard)" = "start guard: waiting for the first ssh login" ]
    [ "$(GUARD=1 "$out/live" start-guard off)" = "start guard: ended" ]
    [ "$(GUARD=0 "$out/live" start-guard off)" = "start guard: off" ]
    GUARD=3 "$out/live" start-guard | grep -q FIRED
    if GUARD=3 "$out/live" start-guard off 2> "$out/said"; then exit 1; fi; grep -q '^too late' "$out/said"
    if "$out/live" start-guard 2>/dev/null || GUARD=1 "$out/live" start-guard on 2>/dev/null; then exit 1; fi
    echo "start guard, live tool: ok"
    [ "$("$out/live" touch-log on 30 2>&1 | head -n 1)" = "stand-in: touch log 30 s" ]
    "$out/live" touch-log off 2>&1 | grep -q '^stand-in: touch log 0 s$'
    for wrong in "on" "on 0" "on 601" "on 5x" "off 3" "5" "on -1"; do said=0; "$out/live" touch-log $wrong 2> "$out/said" || said=$?; if [ $said != 64 ] || grep -q stand-in "$out/said"; then echo "touch-log $wrong: $said"; exit 1; fi; done
    if "$out/live" touch-log > "$out/told" 2>/dev/null || [ -s "$out/told" ]; then exit 1; fi
    [ "$(TOUCH_FRAMES=3 "$out/live" touch-log 2>/dev/null)" = "5.0000     +0.0 ms new  type 2 n 2  | 0 at 500.0625 1000.9375  | 1 up 500.5000 1400.0000
5.0120    +12.0 ms -    type 2 n 2  | 0 at 500.0625 1000.9375  | 1 up 500.5000 1400.0000
5.0240    +12.0 ms new  type 2 n 1  | 0 at 500.0625 1000.9375" ]
    TOUCH_FRAMES=5000 "$out/live" touch-log 2>/dev/null | wc -l | grep -q ' *2040$'
    echo "touch log, live tool: ok"
    "$out/live" boot-cell 2>/dev/null | grep -q '^restart cell: 0x04 (bootloader), writable$'
    [ "$("$out/live" reboot-bootloader 2>&1 >/dev/null)" = "stand-in: order 1
stand-in: sync
stand-in: /usr/libexec/unixnu-launchctl reboot system" ]
    for case in CELL_REFUSED OLD_IMAGE; do       # no checked cell, no restart
        if env $case=1 "$out/live" reboot-bootloader > "$out/said" 2>&1; then exit 1; fi
        grep -q 'NOT restarting' "$out/said"
        if grep -q 'launchctl\|stand-in: reboot' "$out/said"; then cat "$out/said"; exit 1; fi
    done
    LAUNCHD_REFUSED=1 "$out/live" reboot-bootloader 2>&1 | grep -q 'stand-in: reboot 0'
    "$out/live" panic-restart on 2>&1 | grep -q 'stand-in: order 2'
    "$out/live" panic-restart off 2>&1 | grep -q 'stand-in: order 3'
    if "$out/live" panic-restart 2>/dev/null; then exit 1; fi
    echo "restart into the bootloader: ok"
    # the crash on purpose: watchdog, then cell, then what will happen, then the one call that unmounts first (0x800 and no other bit)
    if "$out/live" panic-test now > "$out/told" 2> "$out/said"; then exit 1; fi      # the stand-in comes back, so it says it did not work
    [ "$(grep stand-in "$out/said")" = "stand-in: order 4
stand-in: order 1
stand-in: sleep 5
stand-in: sync
stand-in: reboot_np 0x800 panic-test" ]
    grep -q 'NOT crashed' "$out/said"
    grep -q '6 MINUTES: hold power and volume down' "$out/told"
    grep -q 'FIRST TEST: hold volume down' "$out/told"
    for case in "CELL_REFUSED=1 now" "WATCHDOG_STOPPED=1 now" "CORE_FILE_OPEN=1 now" "NO_WATCHDOG_CHECK=1 now" "OLD_IMAGE=1 now" "NO_REBOOT_NP=1 now" "A=1" "A=1 yes" "A=1 NOW" "A=1 now now"; do
        set -- $case; with=$1; shift
        if env "$with" "$out/live" panic-test "$@" > "$out/told" 2> "$out/said"; then exit 1; fi
        if grep -q 'stand-in: reboot\|launchctl' "$out/said" || grep -q CRASHING "$out/told"; then echo "panic-test $case: went on"; cat "$out/said"; exit 1; fi
        case $with in CELL_REFUSED=1) ;; *) if grep -q 'stand-in: order 1' "$out/said"; then echo "panic-test $case: wrote the cell"; exit 1; fi ;; esac
        grep -q 'NOTHING DONE\|^usage' "$out/said"
        case $with in CORE_FILE_OPEN=1) grep -q '^core file open' "$out/told" ;; esac
    done
    echo "crash on purpose: ok (never made here)"
    "$out/live" stacks live 0.3 2 2>/dev/null | awk '$1 == "at" {at++} $1 == "stack" && NF > 4 {stack++} $1 == "end" && $2 > 50 {end = 1} END {exit !(at && stack && end)}'
    "$out/live" stacks live 0.3 1 main 2>/dev/null | awk '$1 == "thread" {++n; first = $3 > 90} $1 == "end" && $2 > 100 {end = 1} END {exit !(n == 1 && first && end)}'   # one thread, at a real-time priority
    if "$out/live" stacks live 0.3 1 other 2>/dev/null; then exit 1; fi
    "$out/live" cpu 2>/dev/null | awk '/^clock of this core  / {clock = $5 > 500} / cycles$/ {++rows; if ($(NF-1) <= 0) bad = 1} END {exit !(clock && rows > 18 && !bad)}'
    for wrong in 50 "1000 other" "1000 calls other" "calls 1000"; do said=0; "$out/live" profile live 1 $wrong 2>/dev/null || said=$?; if [ $said != 64 ]; then echo "profile $wrong: $said"; exit 1; fi; done
    echo "thread sampler: ok"
    ${CC:-cc} -Wall -Wextra -Wno-unused-function -fobjc-arc -o "$out/stacks" stacks_host.m -framework Foundation -framework CoreGraphics -framework ImageIO -framework IOSurface -framework IOKit
    "$out/stacks" > "$out/recorded" 2>/dev/null; python3 stacks_check.py "$out/recorded"
    "$out/stacks" plain > "$out/recorded" 2>/dev/null; python3 stacks_check.py "$out/recorded"
    ${CC:-cc} -Wall -Wextra -Wno-unused-function -fobjc-arc -o "$out/profile" profile_host.m -framework Foundation -framework CoreGraphics -framework ImageIO -framework IOSurface -framework IOKit
    for stacks in user:1000008 kernel:1000012; do      # user stacks alone, unless the word is there
        "$out/profile" ${stacks%:*} > "$out/profiled" 2> "$out/order"; python3 profile_check.py "$out/profiled"
        # 9 kinds of events, one action on one timer, and both parts off again at the end
        grep -q "^ORDER kd7=0 kd4=300000 kd6=0 filter=9 action.count=1 action.samplers=${stacks#*:} .* kd3=1 sampling=1 .* sampling=0 kd3=0 reset=1 kd7=0 \$" "$out/order"
        [ "$(sed -n '/^profile: /p' "$out/order")" = "profile: start, calling all cores
profile: start, all cores answered
profile: stop, calling all cores
profile: stop, all cores answered" ]
    done
    cp /bin/sleep "$out/mapped"; codesign -f -s - "$out/mapped" 2>/dev/null; "$out/mapped" 60 & pid=$!; sleep 1      # a mapped file, before and after another takes its name
    here=$(stat -f %i "$out/mapped"); "$out/live" maps mapped "$out" > "$out/said"; refused grep -q REPLACED "$out/said"; grep -q " $here .*/mapped$" "$out/said"
    cp "$out/mapped" "$out/new"; mv "$out/new" "$out/mapped"; "$out/live" maps mapped "$out" | grep -q " $here .*/mapped  REPLACED$"
    kill $pid; refused "$out/live" maps no-such-process 2>/dev/null; echo "maps: ok"
    for wrong in 0 0.01 1.1 x "raw 0" "raw 9" "raw 4096" raw "0.5 1" "panel-restart 1"; do said=0; "$out/live" brightness $wrong 2>/dev/null || said=$?; if [ $said != 64 ]; then echo "brightness $wrong: $said"; exit 1; fi; done
    said=0; "$out/live" brightness > "$out/said" || said=$?   # only reads: a Mac laptop has such a service too, another Mac has none
    if ! grep -q "$( [ $said = 0 ] && echo '^panel service: found, last asked for [0-9]* of [0-9]*\.\.[0-9]*$' || echo '^panel service: NOT FOUND$')" "$out/said"; then cat "$out/said"; exit 1; fi; echo "brightness: ok"
    ${CC:-cc} -Wall -Wextra -fobjc-arc -DBENCH_STANDIN -I../.. -I. -o "$out/bench" ../BenchTool.m -framework Foundation
    printf 'wake\nmeasure page 1 700 - swipe 900 1200 150 1200 120\nmeasure app 1 900 Preferences tap 672 1757\n' > "$out/lines"
    "$out/bench" run "$out/lines" | python3 -c 'import json, sys
rows = [json.loads(line) for line in sys.stdin]
assert [r["label"] for r in rows] == ["page", "app"] and all(len(r["shown_us"]) > 30 and not r["real_finger"] for r in rows)
assert rows[0]["front"] == [] and rows[1]["front"] == ["Preferences"]
assert all(len(r["jobs_us"]) >= len(r["shown_us"]) - 2 and all(abs(b - a - 5000) <= 1 for a, b in r["jobs_us"]) for r in rows)'
    BENCH_FINGER=1 "$out/bench" run "$out/lines" | grep -c '"real_finger":true' | grep -qx 2
    refused env BENCH_LOCKED=1 "$out/bench" run "$out/lines" 2>/dev/null
    export BENCH_POWER_FILE="$out/power"
    # wake: DARK LOCKED, how it ends, what it did, its last word. A slow display gets one key; without a display there is no swipe.
    while read -r dark locked ends keys gestures word; do
        rm -f "$BENCH_POWER_FILE"; said=0; BENCH_DARK=$dark BENCH_LOCKED=$locked "$out/bench" wake 2> "$out/said" || said=$?
        did="$said $(grep -c 'stand-in: key, 250 ms, display off' "$out/said" || true) $(grep -c 'stand-in: gesture, 180 ms, display on' "$out/said" || true) $(grep -c stand-in "$out/said" || true)"
        if [ "$did" != "$ends $keys $gestures $((keys + gestures))" ] || [ "$(grep -v stand-in "$out/said")" != "$word" ]; then echo "wake, display $dark, lock $locked: $did"; cat "$out/said"; exit 1; fi
    done <<'END'
0 0 0 0 0
0 2 0 0 0
0 1 3 0 0 the phone stays locked: unlock it by hand
300 0 0 1 0
2500 2 0 1 1
300 1 3 1 3 the phone stays locked: unlock it by hand
60000 0 4 1 0 the display stays off
60000 2 4 1 0 the display stays off
END
    rm -f "$BENCH_POWER_FILE"
    for key in "power:key, 250 ms" "power 90:key, 90 ms" "up:key, 100 ms" "home:key, 100 ms"; do
        BENCH_DARK=300 "$out/bench" key ${key%:*} 2> "$out/said"; grep -q "stand-in: ${key#*:}, display off" "$out/said"
    done
    # The two presses above were the last ones for 5 s, also for wake and a file of lines; the other keys go on.
    printf 'key power\n' > "$out/lines"
    for third in "key power" "key power 1000" wake "run $out/lines"; do
        said=0; BENCH_DARK=300 "$out/bench" $third 2> "$out/said" || said=$?
        if [ $said != 64 ] || grep -q 'stand-in: key' "$out/said" || ! grep -q 'not a third press' "$out/said"; then echo "a third press, $third: $said"; cat "$out/said"; exit 1; fi
    done
    "$out/bench" key up; "$out/bench" key home
    sleep 5; "$out/bench" key power; "$out/bench" key power; refused "$out/bench" key power 2>/dev/null
    printf '\377\377\377\377\377\377\377\177\377\377\377\377\377\377\377\177' > "$BENCH_POWER_FILE"      # times from before a restart
    "$out/bench" key power
    refused env BENCH_POWER_FILE="$out/no/such" "$out/bench" key power 2>/dev/null
    echo "wake, keys: ok"
    refused "$out/bench" swipe 0 0 0 2392 100 2>/dev/null
    refused "$out/bench" pin 1150 0 0 0 10 2>/dev/null
    for kind in pinch pinch-old; do
        printf "measure zoom 1 700 - $kind 540 1200 200 900 300 100\n" > "$out/lines"
        "$out/bench" run "$out/lines" | python3 -c 'import json, sys; r = json.loads(sys.stdin.readline()); assert r["points"] > 30 and 380 < r["finger_ms"] < 600'
    done
    for bad in "pinch 540 200 200 900 300" "pinch 540 1200 0 900 300" "pinch 540 1200 200 900" "pinchx 540 1200 200 900 300"; do
        said=0; "$out/bench" $bad 2>/dev/null || said=$?; if [ $said != 64 ]; then echo "$bad: $said"; exit 1; fi
    done
    set -- 5 250 3 9 90 70 60                                  # the governor's settings are let go at the end, also when a gesture fails or TERM comes
    for tail in 'sleep 10' 'nonsense' 'sleep 3000'; do
        printf 'governor %s\n%s\n' "$*" "$tail" > "$out/lines"
        "$out/bench" run "$out/lines" 2> "$out/said" & pid=$!
        if [ "$tail" = 'sleep 3000' ]; then sleep 1; kill -TERM $pid; fi
        wait $pid || true
        [ "$(grep -c 'stand-in: governor 5 250 3 9 90 70, 60000 ms' "$out/said")" = 1 ]
        grep stand-in "$out/said" | tail -n 1 | grep -q 'governor 0 0 0 0 0 0, 0 ms'
    done
    for bad in '0 1000 6 10 85 50 60' '10 1000 6 9 85 50 60' '0 1000 6 9 85 50 0' '0 1000 6 9 85 50 7201' '0 1000 6 9 x 50 60' '0 1000 -6 9 85 50 60' '0 0 0 0 0 0 0' '5'; do
        refused "$out/bench" governor $bad 2>/dev/null
    done
    "$out/bench" governor | grep -q "governor 0 1000 6 9 85 50: the image's own"
    "$out/bench" stats | grep -q '"governor":\[0,1000,6,9,85,50\],"governor_held":false'
    printf 'count Preferences where 60\nmeasure app 1 900 Preferences tap 672 1757 60\ncount 0\nmeasure app 2 900 Preferences tap 672 1757 60\n' > "$out/lines"
    "$out/bench" run "$out/lines" 2> "$out/said" | python3 -c 'import json, sys
a, b = [json.loads(line) for line in sys.stdin]
c = a["counts"]; s = c["stretches"]; lift = a["finger_ms"] * 1e6
assert "counts" not in b and c["group"] == "where" and c["events"] == [0x23, 0x24, 0x815c, 0x8167, 0x815b, 0x4005] and c["status"] == [1] * 8 and not c["lost"] and c["on"]
assert -1e6 < s[0][0] <= 0 and lift + 598e6 < s[-1][0] <= lift + 601e6 and all(abs(y[0] - x[0] - 1e6) < 200 for x, y in zip(s, s[1:]))
assert all(abs(x[1] - 700000) < 100 and x[3] == 1 and abs(x[4] - i * 100000) < 100 and x[6:] == [x[5] // 100 * k for k in range(1, 7)] for i, x in enumerate(s))
assert {x[2] for x in s} == {2, 4, 5, 6, 7}'
    [ "$(grep -c 'count on, event 0x23, 60000 ms' "$out/said")" = 1 ]
    grep 'stand-in: count' "$out/said" | tail -n 1 | grep -q 'count off'
    printf 'count Preferences often 60\nmeasure app 1 900 Preferences tap 672 1757 60\n' > "$out/lines"       # the end turns it off, too
    "$out/bench" run "$out/lines" 2> "$out/said" | grep -q '"group":"often","on":true,"events":\[8,53,52,42,33112,33124\]'
    grep 'stand-in: count' "$out/said" | tail -n 1 | grep -q 'count off'
    COUNTS_REFUSED=1 "$out/bench" run "$out/lines" 2> "$out/said" | python3 -c 'import json, sys
c = json.loads(sys.stdin.readline())["counts"]
assert c["status"] == [3] * 8 and c["stretches"] and all(x[3] == 0 and not any(x[5:]) for x in c["stretches"])'   # times and cores remain
    grep -q '^core 7: not available: the system register was refused$' "$out/said"
    if COUNTS_CHANGED=1 "$out/bench" run "$out/lines" > /dev/null 2> "$out/said"; then exit 1; fi; grep -q '^core 5: not usable' "$out/said"
    if COUNTS_OLD=1 "$out/bench" run "$out/lines" > /dev/null 2> "$out/said"; then exit 1; fi; grep -q 'this image.s kernel cannot count' "$out/said"
    printf 'count Preferences where 60\nsleep 3000\n' > "$out/lines"; "$out/bench" run "$out/lines" 2> "$out/said" & pid=$!; sleep 1; kill -TERM $pid; wait $pid || true
    grep stand-in "$out/said" | tail -n 1 | grep -q 'count off'
    for bad in 'Preferences where 0' 'Preferences where 901' 'Preferences all 60' 'Preferences where' 'cost 1'; do said=0; "$out/bench" count $bad 2>/dev/null || said=$?; if [ $said != 64 ]; then echo "count $bad: $said"; exit 1; fi; done
    COUNTS_NONE=1 "$out/bench" count 0 2>/dev/null; if COUNTS_NONE=1 "$out/bench" count 2> "$out/said"; then exit 1; fi; grep -q 'nothing counted since the start' "$out/said"
    "$out/bench" count | grep -q '0x815c STALL_FRONTEND_TLB '; "$out/bench" count cost 2>/dev/null | grep -q '^a system call: [0-9]* ns off, '
    echo "bench program: ok"
fi
