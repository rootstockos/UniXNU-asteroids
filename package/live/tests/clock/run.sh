#!/bin/sh
# run.sh KERN_EXEC ARMDTPLATFORM: the saved clock over several starts, out of the patched bsd/kern/kern_exec.c and ArmDTPlatform.cpp.
# Then every rule is taken out once: the test has to notice.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
cut() { # KERN_EXEC ARMDTPLATFORM
    sed -n '/^static const char native_rtc_offset_path/,/^native_owner_data_prepare(/p' "$1" | sed '$d' | sed '$d' > "$out/kernel.inc"
    grep -q native_rtc_offset_restore "$out/kernel.inc" || { echo "no clock in $1"; exit 2; }
    sed -i.bak '/^__attribute__((weak)) int$/,/^}/d; /^int armdt_rtc_restore(/d; /^int native_rtc_offset_store(int64_t offset);/d' "$out/kernel.inc"
    echo 'static void forget_kernel(void) { native_rtc_offset_status[0] = -1; native_rtc_saved[0] = native_rtc_saved[1] = 0; native_rtc_doubted = false; }' >> "$out/kernel.inc"
    { echo 'namespace {'; sed -n '/^bool gRTCOffsetRestored;/,/^\/\/ The published IORTC driver/p' "$2" | sed '$d'; echo '}'; } > "$out/platform_state.inc"
    { echo 'namespace {'; sed -n '/^\/\/ Seconds of the RTC counter itself/,/^\/\/ Serialized empty name lists/p' "$2" | sed '$d'
      echo 'static void forget_platform(void) { gRTCFirstCounter = gRTCFirstUptime = 0; }'; } > "$out/platform.inc"
    ${CXX:-c++} -std=c++17 -Wall -Wextra -Wno-unused -Wno-attributes -Wno-missing-field-initializers -fsanitize=undefined,address -I"$out" -o "$out/clock" clock_host.cpp
}
cut "$1" "$2"; "$out/clock"
spoil() { # NAME FILE FROM TO
    cp "$k" "$out/k.c"; cp "$p" "$out/p.cpp"; python3 - "$out/$2" "$3" "$4" <<'P'
import sys
path, a, b = sys.argv[1:]; s = open(path).read(); assert s.count(a) == 1, (s.count(a), a); open(path, 'w').write(s.replace(a, b))
P
    cut "$out/k.c" "$out/p.cpp"; if "$out/clock" > /dev/null 2>&1; then echo "not noticed: $1"; exit 1; fi; echo "  noticed without: $1"
}
k=$1 p=$2
spoil "the look at the uptime" p.cpp 'if (first != 0 && !counterWentOn (first, counter, elapsed)) {' 'if (false) {'
spoil "the second line" k.c 'if (native_rtc_doubted) {' 'if (false) {'
spoil "taking the second line" k.c 'second = two && armdt' 'second = false && armdt'
spoil "dropping the second line" k.c '} else if (two && !native_rtc_doubted) {' '} else if (false) {'
spoil "the file's time" k.c 'if (!error && saved.tv_sec > 0 && wall <' 'if (false && wall <'
spoil "the slack" p.cpp 'slack = 2 + elapsed / 1000' 'slack = 2'
