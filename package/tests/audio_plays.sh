#!/bin/sh
# Host test of ../AudioPlays.h, and that it finds planted mistakes.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
mkdir "$out/tests"; cp ../ShengAudioAbi.h "$out"; cp audio_plays_host.c "$out/tests"
build() { ${CC:-cc} -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined,address -o "$out/host" "$out/tests/audio_plays_host.c"; }
cp ../AudioPlays.h "$out"; build; "$out/host"
plant() {   # NAME SED: the test must fail with this mistake
    sed "$2" ../AudioPlays.h > "$out/AudioPlays.h"
    if cmp -s ../AudioPlays.h "$out/AudioPlays.h"; then echo "$1: nothing planted"; exit 1; fi
    build
    if "$out/host" > /dev/null 2>&1; then echo "$1: not found"; exit 1; fi
}
plant oldest-lost 's/plays - SHENG_AUDIO_VOLUME_PLAYS : 0/plays - SHENG_AUDIO_VOLUME_PLAYS + 1 : 0/'
plant still-playing 's/end ? (int)(end - start) : -1/(int)(end - start)/'
plant swapped 's/peak_mix, v->play\[s\].peak_out/peak_out, v->play[s].peak_mix/'
plant past-the-end 's/size - (size_t)n,/size,/'
plant timing-of-another-play 's/t->loud\[s\].written_ms/t->loud[(s + 1) % 10].written_ms/'
plant oldest-sets 's/sets > 4 ? sets - 4 : 0/sets > 4 ? sets - 8 : 0/'
echo "audio plays: six planted mistakes found"
