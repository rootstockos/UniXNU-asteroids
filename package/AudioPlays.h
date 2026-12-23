// SPDX-License-Identifier: BSD-2-Clause-Patent
// The last sounds as the audio plug-in handed them over (kern.audio_plays), so that a key click or the lock sound can be judged while the phone
// runs. Times and loudness only, no samples. One line for the volume, then one for each sound: start in ms since boot, length in ms (-1 still
// playing), the loudest sample before and after the volume (of 32767) and the volume in thousandths of a dB. "0 > 0" is silence.
#ifndef AUDIO_PLAYS_H
#define AUDIO_PLAYS_H
#include "ShengAudioAbi.h"

static int audio_plays_text(const ShengAudioVolume *v, char *text, size_t size) {
    const uint32_t plays = v->plays, first = plays > SHENG_AUDIO_VOLUME_PLAYS ? plays - SHENG_AUDIO_VOLUME_PLAYS : 0;
    int n = scnprintf(text, size, "plays %u volume %d%s", plays, v->millidb, v->muted ? " muted" : "");
    for (uint32_t i = first; i != plays; ++i) {
        const uint32_t s = i % SHENG_AUDIO_VOLUME_PLAYS, start = v->play[s].start_ms, end = v->play[s].end_ms;
        n += scnprintf(text + n, size - (size_t)n, "\n%u: %u + %d ms, %u > %u at %d", i + 1, start, end ? (int)(end - start) : -1,
                       v->play[s].peak_mix, v->play[s].peak_out, v->play[s].millidb);
    }
    return n;
}
#endif
