#!/bin/sh
# Host test of the touch path: the board's decode() and publish() and the HID driver's touchSend(), cut out of their sources, in front of a
# model of what IOHIDEventDriver makes of a report. HID_SOURCE: NativeHidInput.cpp, if drivers/ShengHidInput is not checked out.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
hid=${HID_SOURCE:-../../drivers/ShengHidInput/NativeHidInput.cpp}
if [ ! -f "$hid" ]; then echo "touch: NOT RUN, no NativeHidInput.cpp (git submodule update --init drivers/ShengHidInput)"; exit 0; fi
plain() { sed 's/__asm__ volatile([^;]*);//g'; }        # one thread here, no barriers
sed -n '/^\/\/ Decoded contact/,/^#if ASTEROIDS_BENCH/p' ../AsteroidsTouchProbe.cpp | sed '$d' | plain > "$out/board.inc"
sed -n '/^#define TOUCH_FINGERS/p' "$hid" > "$out/fingers.inc"
{ sed -n '/^    uint32_t lastSeq=0;/,/^    }/p' "$hid"; sed -n '/^    void touchSend() {/,/^    }/p' "$hid"; } | plain > "$out/hid.inc"
build() { ${CXX:-c++} -std=c++17 -Wall -Wextra -Wno-misleading-indentation -fsanitize=undefined,address -I"$out" -o "$out/touch" touch_host.cpp; }
build; "$out/touch"
cp "$out/board.inc" "$out/right.inc"
plant() {   # NAME SED COMPLAINT: a copy with this one change has to fail
    sed "$2" "$out/right.inc" > "$out/board.inc"
    if cmp -s "$out/right.inc" "$out/board.inc"; then echo "$1: nothing was changed"; exit 1; fi
    build; if "$out/touch" > "$out/said"; then echo "$1: the test does not see it"; exit 1; fi
    if ! grep -q "$3" "$out/said"; then echo "$1: another complaint:"; cat "$out/said"; exit 1; fi
}
plant numbers-from-0 's/^constexpr int kFirstContact = 1;/constexpr int kFirstContact = 0;/' '^finger 0 lifted at 0,0 while it was down'
plant senseless-lifts 's/return ++senseless < kSenseless ? -1 : 0;/return 0;/' 'while it was down'
plant senseless-for-good 's/return ++senseless < kSenseless ? -1 : 0;/return -1;/' 'left a finger down'
plant checksum-ignored 's/if (checksum && /if ((checksum || true) \&\& /' .
plant whole-pixels 's/int px = c\[i\].x, py = c\[i\].y/int px = c[i].x \/ 16 * 16, py = c[i].y \/ 16 * 16/' 'is off by'
echo "touch: ok, and five planted mistakes are seen"
