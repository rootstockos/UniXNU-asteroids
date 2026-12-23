#!/bin/sh
# Host test of DdrVote.h, then the same test on copies with one mistake each, which it has to refuse.
set -e
cd "$(dirname "$0")/.."; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
build() { ${CC:-cc} -std=c11 -Wall -Wextra -Werror -I"$1" -I. -o "$out/test" tests/ddr_vote_host.c QcomRpmh.c; }
mkdir "$out/plain"; cp DdrVote.h "$out/plain/"; build "$out/plain"; "$out/test"
planted=0
plant() {   # NAME SED: a copy with this one change has to fail
    mkdir "$out/$1"; sed "$2" DdrVote.h > "$out/$1/DdrVote.h"
    if cmp -s DdrVote.h "$out/$1/DdrVote.h"; then echo "$1: nothing was changed"; exit 1; fi
    build "$out/$1"; if "$out/test" > "$out/said"; then echo "$1: the test does not see it"; exit 1; fi
    planted=$((planted + 1))
}
plant zero-when-off 's/return sent & AcvPerf ? AcvOn : 0;/return sent \& 0;/'
plant sent-when-never-on 's/return sent & AcvPerf ? AcvOn : 0;/return sent | AcvOn;/'
plant commit-on-all 's/(last ? DDR_COMMIT : 0)/DDR_COMMIT/'
plant wait-on-all 's/r->wait |= last << i;/r->wait |= 1u << i;/'
plant unsorted 's/vcd\[order\[j\]\] < vcd\[order\[j - 1\]\]/0/'
plant perf-in-mid 's/tier >= MemTierHigh/tier >= MemTierMid/'
plant gpu-bit 's/AcvPerf = 0x2/AcvPerf = 0x4/'
echo "ddr vote: $planted planted mistakes seen"
