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
# The numbering before the repair has to fail, or this test sees nothing.
sed -i.bak 's/^constexpr int kFirstContact = 1;.*/constexpr int kFirstContact = 0;/' "$out/board.inc"
if cmp -s "$out/board.inc" "$out/board.inc.bak"; then echo "touch: the numbering was not found"; exit 1; fi
build; if "$out/touch" > "$out/said"; then echo "touch: the old numbering passed"; exit 1; fi
grep -q '^finger 0 lifted at 0,0 while it was down' "$out/said"; echo "touch: ok, and the old numbering fails"
