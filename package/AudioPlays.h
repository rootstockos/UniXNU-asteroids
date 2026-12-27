// SPDX-License-Identifier: BSD-2-Clause-Patent
// The last sounds as the audio plug-in handed them over and as they left for the speaker (kern.audio_plays), so that a key click or the lock sound can be judged while the phone
// runs. Times and loudness only, no samples. One line for the volume, then one for each sound: start in ms since boot, length in ms (-1 still
// playing), the loudest sample before and after the volume (of 32767) and the volume, in thousandths of a dB, that it left with. "0 > 0" is
// silence. The second number comes about 0.3 s after the first, when the sound leaves the ring: "138 > 0" for longer means it was lost there.
//
// Then the timing, in ms since boot: "loudest": when the loudest sample of the last three sounds was written and is heard. "set": the last four
// times iOS set the volume, and when the furthest frame written until then is heard. "hold": the last four volumes given to a sound, by the
// sound when it was written or by a rise that reached back to it, and the moment of hearing from which they hold.
#ifndef AUDIO_PLAYS_H
#define AUDIO_PLAYS_H
#include "ShengAudioAbi.h"

static int audio_plays_text(const ShengAudioVolume *v, const ShengAudioTiming *t, char *text, size_t size) {
    const uint32_t plays = v->plays, first = plays > SHENG_AUDIO_VOLUME_PLAYS ? plays - SHENG_AUDIO_VOLUME_PLAYS : 0;
    int n = scnprintf(text, size, "plays %u volume %d%s", plays, v->millidb, v->muted ? " muted" : "");
    for (uint32_t i = first; i != plays; ++i) {
        const uint32_t s = i % SHENG_AUDIO_VOLUME_PLAYS, start = v->play[s].start_ms, end = v->play[s].end_ms;
        n += scnprintf(text + n, size - (size_t)n, "\n%u: %u + %d ms, %u > %u at %d", i + 1, start, end ? (int)(end - start) : -1,
                       v->play[s].peak_mix, v->play[s].peak_out, v->play[s].millidb);
    }
    for (uint32_t i = plays - first > 3 ? plays - 3 : first; i != plays; ++i) {
        const uint32_t s = i % SHENG_AUDIO_VOLUME_PLAYS;
        if (v->play[s].peak_mix) n += scnprintf(text + n, size - (size_t)n, "\nloudest of %u: written %u, heard %u", i + 1, t->loud[s].written_ms, t->loud[s].heard_ms);
    }
    const uint32_t sets = t->sets, holds = t->holds;
    for (uint32_t i = sets > 4 ? sets - 4 : 0; i != sets; ++i) {
        const uint32_t s = i % SHENG_AUDIO_TIMING_SETS;
        n += scnprintf(text + n, size - (size_t)n, "\nset %u: at %u to %d%s, written up to %u", i + 1, t->set[s].ms, t->set[s].millidb,
                       t->set[s].muted ? " muted" : "", t->set[s].heard_ms);
    }
    for (uint32_t i = holds > 4 ? holds - 4 : 0; i != holds; ++i) {
        const uint32_t s = i % SHENG_AUDIO_TIMING_HOLDS;
        n += scnprintf(text + n, size - (size_t)n, "\nhold %u: at %u by a %s, %d from %u", i + 1, t->hold[s].ms, t->hold[s].back ? "rise" : "sound",
                       t->hold[s].millidb, t->hold[s].from_ms);
    }
    return n;
}
#endif
