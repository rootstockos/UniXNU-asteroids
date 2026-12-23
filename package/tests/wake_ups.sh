#!/bin/sh
# Host test of ../WakeUps.h, and that it finds planted mistakes.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
mkdir "$out/tests"; cp wake_ups_host.c "$out/tests"
build() { ${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined,address -o "$out/host" "$out/tests/wake_ups_host.c"; }
cp ../WakeUps.h "$out"; build; "$out/host"
plant() {   # NAME SED: the test must fail with this mistake
    sed "$2" ../WakeUps.h > "$out/WakeUps.h"
    if cmp -s ../WakeUps.h "$out/WakeUps.h"; then echo "$1: nothing planted"; exit 1; fi
    build
    if "$out/host" > /dev/null 2>&1; then echo "$1: not found"; exit 1; fi
}
plant last-line-lost 's/id < 1020; ++id/id < 1019; ++id/'
plant count-cut 's/ %u:%llu", id, (unsigned long long)count/ %u:%u", id, (uint32_t)count/'
plant swapped 's/ %u", w->ipi\[c\]/ %u", w->timer[c]/'
plant age-of-nothing 's/w->gauge_us && //'
plant past-the-end 's/size - (size_t)n, " %u:/size, " %u:/'
plant too-small 's/WAKE_UPS_TEXT 3200u/WAKE_UPS_TEXT 1600u/'
echo "wake-ups: six planted mistakes found"
