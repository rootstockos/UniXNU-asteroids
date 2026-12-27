#!/bin/sh
# Host test of ../ShengBattmgr.c: the 3a's sign of the battery current, sheng's when asked for, and that a mistake in either is found.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
mkdir "$out/tests"; cp ../ShengBattmgr.h "$out"; cp battmgr_host.c "$out/tests"
run() { ${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined,address -DSHENG_BATTMGR_DISCHARGE_POSITIVE="$1" -o "$out/host" "$out/tests/battmgr_host.c" "$out/ShengBattmgr.c" && "$out/host"; }
cp ../ShengBattmgr.c "$out"; run 0; run 1
grep -q '^#define SHENG_BATTMGR_DISCHARGE_POSITIVE 0$' ../ShengBattmgr.c || { echo "this board must count charging as positive"; exit 1; }
sed 's/-V(BmCurrent) : V(BmCurrent)/V(BmCurrent) : -V(BmCurrent)/' ../ShengBattmgr.c > "$out/ShengBattmgr.c"
! cmp -s ../ShengBattmgr.c "$out/ShengBattmgr.c" || { echo "nothing planted"; exit 1; }
for sign in 0 1; do if run $sign > /dev/null 2>&1; then echo "wrong sign $sign: not found"; exit 1; fi; done
echo "battery values: the wrong sign is found both ways"
