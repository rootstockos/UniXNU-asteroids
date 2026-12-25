#!/bin/sh
# Host test of ../ShengAudioVolume.h, and that it finds planted mistakes; the first one is how it was before,
# the second dates a change by the write position.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
build() {   # NAME SED
    mkdir -p "$out/$1/tests"; cp ../ShengAudioAbi.h "$out/$1"; cp audio_volume_host.c "$out/$1/tests"; sed "$2" ../ShengAudioVolume.h > "$out/$1/ShengAudioVolume.h"
    ${CC:-cc} -std=gnu11 -O2 ${3:--Wall -Wextra -Werror} -fsanitize=undefined,address -o "$out/$1/host" "$out/$1/tests/audio_volume_host.c" -lm
}
build right ''; "$out/right/host"
plant() {   # NAME SED TEXT: the test must fail with this mistake, and with this text
    build "$1" "$2" -w
    if cmp -s ../ShengAudioVolume.h "$out/$1/ShengAudioVolume.h"; then echo "$1: nothing planted"; exit 1; fi
    if "$out/$1/host" > "$out/$1/said" 2>&1; then echo "$1: not found"; exit 1; fi
    grep -q "$3" "$out/$1/said" || { echo "$1: found for another reason:"; head -n 3 "$out/$1/said"; exit 1; }
}
n=0; jobs=
while IFS='|' read -r name change text; do plant "$name" "$change" "$text" & jobs="$jobs $!"; n=$((n + 1)); done <<'LIST'
a-rise-does-not-reach-back|s/if (!rise .. w->onset <= taken) return false;/return false;/|volume after the click: the click leaves at 8, not at 138
dated-by-a-position-further-on|s/SHENG_AUDIO_VOLUME_RAMP : t, w->gain/SHENG_AUDIO_VOLUME_RAMP + 14331 : t, w->gain/|volume before the click: the click leaves at 8, not at 138
older-entry-wins|s/for (uint32_t back = 1; back < SHENG_AUDIO_GAIN_CHANGES \&\& back <= count; ++back)/for (uint32_t back = count < 59 ? count : 59; back; --back)/|the click leaves at 8
a-rise-reaches-into-older-sound|s/w->onset <= taken) return/w->onset + 40000 <= taken) return/|older sound: 8191
every-sound-is-a-new-one|s/begins = quiet >= SHENG_AUDIO_VOLUME_RAMP;/begins = true;/|the click leaves at 71
a-step-for-a-ramp|s/s->target = target; s->left = SHENG_AUDIO_VOLUME_RAMP;/s->target = target; s->left = 1;/|in one sample: a click
ramp-inside-the-click|s/at - SHENG_AUDIO_VOLUME_RAMP : t, w->gain/at : t, w->gain/|the click leaves at
mute-only-by-its-place|s/s->open_target = open; s->open_left = SHENG_AUDIO_VOLUME_RAMP;/s->open_target = open; s->open = s->open_target = SHENG_AUDIO_GAIN_ONE;/|not silent 10 ms after the mute
sound-stays-in-the-ring|s/at\[c\] = 0;//|after the fall: 16353
whole-ring-dropped-at-the-start|s/i <= SHENG_AUDIO_RING_FRAMES \/ 2/i <= SHENG_AUDIO_RING_FRAMES/|the start of the sound is gone
overdue-frames-kept|s/i <= SHENG_AUDIO_RING_FRAMES \/ 2/i < 1/|old sound
louder-than-0-dB|s/gain > SHENG_AUDIO_GAIN_ONE ? SHENG_AUDIO_GAIN_ONE : gain/gain/|louder than 0 dB
LIST
bad=0; for job in $jobs; do wait "$job" || bad=1; done; [ $bad = 0 ]
echo "audio volume: $n planted mistakes found"
