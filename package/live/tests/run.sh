#!/bin/sh
# Host tests of the live access tools.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
sed -n '/^static int new_text(/,/^}/p' ../LiveTool.m > "$out/new_text.inc"
${CC:-cc} -Wall -Wextra -I"$out" -o "$out/new_text" new_text_host.c && "$out/new_text"
${CC:-cc} -Wall -Wextra -fsanitize=undefined,address -o "$out/bench_host" bench_host.c && "$out/bench_host"
${CXX:-c++} -std=c++17 -O1 -Wall -Wextra -fsanitize=undefined,address -o "$out/dcvs_host" dcvs_host.cpp && "$out/dcvs_host"
sed 's/volatile uint32_t \*/Reg */g' ../../BootResetCore.h > "$out/BootResetCoreModel.h"
${CXX:-c++} -std=c++17 -Wall -Wextra -fsanitize=undefined,address -I"$out" -o "$out/boot_reset_host" boot_reset_host.cpp && "$out/boot_reset_host"
sed -n '/^enum {GunyahWdtControl/,/^\/\/ Writes "bootloader"/p' ../../BootReset.c | sed 's/__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f))/f = 1000000/' > "$out/watchdog.inc"
sed -n '/^extern int boot_reset_watchdog_taken/p; /^static void uke_gunyah_wdt_pet_thread/,/^}/p; /^static int uke_gunyah_wdt_started/,/^}/p' ../../BootWatchdogPolicy.c > "$out/pet.inc"
sed -n '/^#define START_GUARD_PRIORITY/,/^\/\/ end of the start guard/p' ../../BenchProbe.c > "$out/guard.inc"
sed -n '/^void boot_lab_early/,/^}/p' ../../BenchProbe.c > "$out/early.inc"
${CC:-cc} -Wall -Wextra -Werror -fsanitize=undefined,address -I"$out" -o "$out/watchdog_host" watchdog_host.c -lpthread
"$out/watchdog_host"
if [ "$(uname)" = Darwin ]; then   # the phone program against a pretended kernel and screen
    ${CC:-cc} -Wall -Wextra -Werror -fobjc-arc -fsanitize=undefined,address -o "$out/labapp" labapp_host.m -framework Foundation
    "$out/labapp" "$out/phone" 2> "$out/said" || { tail -n 5 "$out/said"; exit 1; }
    ${CC:-cc} -Wall -Wextra -Werror -fobjc-arc -include reboot_standin.h -I../.. -I. -o "$out/live" ../LiveTool.m -framework Foundation -framework CoreGraphics -framework ImageIO -framework IOSurface
    echo 'static const char *const kCommands[][2] = {{"live", "x"}};' > "$out/live_commands.h"
    ${CC:-cc} -Wall -Wextra -Werror -Wno-unused-function -I"$out" -o "$out/live_access" live_access_host.c
    "$out/live_access"
    [ "$(GUARD=1 "$out/live" start-guard)" = "start guard: waiting for the first ssh login" ]
    [ "$(GUARD=1 "$out/live" start-guard off)" = "start guard: ended" ]
    [ "$(GUARD=0 "$out/live" start-guard off)" = "start guard: off" ]
    GUARD=3 "$out/live" start-guard | grep -q FIRED
    if GUARD=3 "$out/live" start-guard off 2> "$out/said"; then exit 1; fi; grep -q '^too late' "$out/said"
    if "$out/live" start-guard 2>/dev/null || GUARD=1 "$out/live" start-guard on 2>/dev/null; then exit 1; fi
    echo "start guard, live tool: ok"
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
    here=$(stat -f %i "$out/mapped"); "$out/live" maps mapped "$out" > "$out/said"; ! grep -q REPLACED "$out/said"; grep -q " $here .*/mapped$" "$out/said"
    cp "$out/mapped" "$out/new"; mv "$out/new" "$out/mapped"; "$out/live" maps mapped "$out" | grep -q " $here .*/mapped  REPLACED$"
    kill $pid; ! "$out/live" maps no-such-process 2>/dev/null; echo "maps: ok"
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
    ! BENCH_LOCKED=1 "$out/bench" run "$out/lines" 2>/dev/null
    ! "$out/bench" swipe 0 0 0 2392 100 2>/dev/null
    ! "$out/bench" pin 1150 0 0 0 10 2>/dev/null
    set -- 5 250 3 9 90 70 60                                  # the governor's settings are let go at the end, also when a gesture fails or TERM comes
    for tail in 'sleep 10' 'nonsense' 'sleep 3000'; do
        printf 'governor %s\n%s\n' "$*" "$tail" > "$out/lines"
        "$out/bench" run "$out/lines" 2> "$out/said" & pid=$!
        if [ "$tail" = 'sleep 3000' ]; then sleep 1; kill -TERM $pid; fi
        wait $pid || true
        [ "$(grep -c 'stand-in: governor 5 250 3 9 90 70, 60000 ms' "$out/said")" = 1 ] && grep stand-in "$out/said" | tail -n 1 | grep -q 'governor 0 0 0 0 0 0, 0 ms'
    done
    for bad in '0 1000 6 10 85 50 60' '10 1000 6 9 85 50 60' '0 1000 6 9 85 50 0' '0 1000 6 9 85 50 7201' '0 1000 6 9 x 50 60' '0 1000 -6 9 85 50 60' '0 0 0 0 0 0 0' '5'; do
        ! "$out/bench" governor $bad 2>/dev/null
    done
    "$out/bench" governor | grep -q "governor 0 1000 6 9 85 50: the image's own"
    "$out/bench" stats | grep -q '"governor":\[0,1000,6,9,85,50\],"governor_held":false'
    echo "bench program: ok"
fi
