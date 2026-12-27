/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The output volume, applied where a sound leaves the playback ring. The plug-in writes the ring about 0.3 s before the sound is heard. With the
 * volume applied there, iOS's key click after a pause kept the old volume whenever iOS handed the click over before it raised the volume. iOS does
 * the two in either order: the volume 12 ms after the sound engine, and 53 ms before it, were both seen. Around that moment it also changes the
 * size of its writes and places them anew, 0.3 s further on or back, so the write position says nothing about when a volume holds.
 *
 * So the ring holds the sound at full level and the volume belongs to the sound that is written:
 *   - A sound gets the volume in force when it is written, at the place it is written to. Silence changes nothing.
 *   - A rise also reaches back to the start of the sound written last, if there was silence before it and it has not begun to leave the ring.
 *     A sound before that silence keeps its volume.
 *   - A fall, and a rise in the middle of a sound that goes on, hold from the next write.
 * Every change is a ramp; behind silence the ramp lies in the silence. The mute also works at once on everything that is still in the ring.
 *
 * Plain C for the plug-in, the kernel service and the host test (tests/audio_volume_host.c). No floating point in the kernel's part. */
#ifndef SHENG_AUDIO_VOLUME_H
#define SHENG_AUDIO_VOLUME_H
#include "ShengAudioAbi.h"
#include <stdbool.h>

#define SHENG_AUDIO_VOLUME_RAMP 480u       /* 10 ms; also the least silence that separates two sounds */

/* ---- the plug-in's side ---- */

typedef struct {
    uint32_t gain;                         /* the volume in force */
    int32_t millidb;
    uint64_t onset;                        /* where the sound written last begins behind silence */
} ShengAudioVolumeWriter;

/* The caller holds a lock for these two; the service only reads. From frame from on gain holds, whatever was said before about later frames. */
static inline void sheng_audio_volume_hold(ShengAudioGain *g, uint64_t from, uint32_t gain, int32_t millidb) {
    const uint32_t count = g->count, n = count % SHENG_AUDIO_GAIN_CHANGES;
    g->change[n].frame = from;
    g->change[n].gain = gain;
    g->change[n].millidb = millidb;
    __atomic_store_n(&g->count, count + 1, __ATOMIC_RELEASE);
}

/* iOS sets the volume or the mute. taken: the next frame the service takes. Returns true if the change reaches back to the sound written last. */
static inline bool sheng_audio_volume_set(ShengAudioVolumeWriter *w, ShengAudioGain *g, uint32_t gain, int32_t millidb, bool muted, uint64_t taken) {
    const bool rise = (muted ? 0 : gain) > w->gain;
    g->muted = muted;
    w->gain = muted ? 0 : gain;
    w->millidb = millidb;
    if (!g->count) sheng_audio_volume_hold(g, 0, w->gain, millidb);
    if (!rise || w->onset <= taken) return false;
    sheng_audio_volume_hold(g, w->onset - SHENG_AUDIO_VOLUME_RAMP, w->gain, millidb);
    return true;
}

#ifndef KERNEL
/* Adds one sample (full scale 1.0) to what the ring holds. The ring has room for 256 times full scale, so sounds that are only too loud together
 * at full volume are not cut before the volume. */
static inline void sheng_audio_ring_add(int32_t *at, float sample) {
    const float scaled = sample * 32767.0f * (float)SHENG_AUDIO_RING_ONE;
    const int64_t sum = (int64_t)*at + (scaled >= 1073741824.0f ? 1073741824 : scaled <= -1073741824.0f ? -1073741824 : scaled == scaled ? (int32_t)scaled : 0);
    *at = (int32_t)(sum > INT32_MAX ? INT32_MAX : sum < -INT32_MAX ? -INT32_MAX : sum);
}

/* Before frames of sound (interleaved, not silent throughout) are added to the ring at sample time t: they get the volume in force. Returns true
 * if that needed a new entry. */
static inline bool sheng_audio_volume_write(ShengAudioVolumeWriter *w, ShengAudioGain *g, const int32_t *ring, const float *src, uint64_t t, uint32_t frames) {
    uint32_t quiet = 0;                    /* silent frames before this one: read from the ring itself, so a write that is placed anew is right too */
    bool first = true, added = false;
    while (quiet < SHENG_AUDIO_VOLUME_RAMP && quiet < t) {
        const int32_t *at = ring + ((t - 1 - quiet) % SHENG_AUDIO_RING_FRAMES) * SHENG_AUDIO_OUT_CHANNELS;
        if (at[0] >= SHENG_AUDIO_RING_ONE || at[0] <= -SHENG_AUDIO_RING_ONE || at[1] >= SHENG_AUDIO_RING_ONE || at[1] <= -SHENG_AUDIO_RING_ONE) break;
        ++quiet;
    }
    for (uint32_t i = 0; i < frames; ++i) {
        const float l = src[2 * i] * 32767.0f, r = src[2 * i + 1] * 32767.0f;
        if (l < 1.0f && l > -1.0f && r < 1.0f && r > -1.0f) {++quiet; continue;}
        const bool begins = quiet >= SHENG_AUDIO_VOLUME_RAMP;
        const uint64_t at = t + i;
        quiet = 0;
        if (begins) w->onset = at;
        if (!first) continue;
        first = false;
        const uint32_t newest = (g->count - 1) % SHENG_AUDIO_GAIN_CHANGES;
        if (g->count && g->change[newest].gain == w->gain && g->change[newest].frame <= at) continue;
        sheng_audio_volume_hold(g, begins && at > SHENG_AUDIO_VOLUME_RAMP ? at - SHENG_AUDIO_VOLUME_RAMP : t, w->gain, w->millidb);
        added = true;
    }
    return added;
}
#endif

/* ---- the kernel's side ---- */

typedef struct {
    uint64_t next;                         /* the frame at which the list has to be asked again */
    uint32_t gain, target, left;           /* the gain in use, where its ramp ends, and the frames to go */
    uint32_t open, open_target, open_left; /* the same for the mute that works at once: SHENG_AUDIO_GAIN_ONE is open */
    int32_t millidb;                       /* the volume of target, for the record */
} ShengAudioVolumeState;

static inline uint32_t sheng_audio_ramp(uint32_t now, uint32_t target, uint32_t *left) {
    if (!*left) return target;
    const int64_t next = (int64_t)now + ((int64_t)target - (int64_t)now) / (int64_t)*left;
    *left -= 1;
    return *left ? (uint32_t)next : target;
}

/* The volume at frame: the newest entry that holds from there or before; next: where a newer one begins. An entry that is being written is not in
 * count yet; the oldest slot may be the one, so it is left out. */
static inline void sheng_audio_volume_at(ShengAudioVolumeState *s, const ShengAudioGain *g, uint32_t count, uint64_t frame) {
    s->next = ~0ull;
    for (uint32_t back = 1; back < SHENG_AUDIO_GAIN_CHANGES && back <= count; ++back) {
        const uint32_t n = (count - back) % SHENG_AUDIO_GAIN_CHANGES;
        const uint64_t from = g->change[n].frame;
        if (from > frame) {if (from < s->next) s->next = from; continue;}
        const uint32_t gain = g->change[n].gain, target = gain > SHENG_AUDIO_GAIN_ONE ? SHENG_AUDIO_GAIN_ONE : gain;    /* attenuation only */
        if (target != s->target) {s->target = target; s->left = SHENG_AUDIO_VOLUME_RAMP;}
        s->millidb = g->change[n].millidb;
        return;
    }
}

/* The path starts at frame: the volume that holds there, without a ramp. */
static inline void sheng_audio_volume_begin(ShengAudioVolumeState *s, const ShengAudioGain *g, uint64_t frame) {
    sheng_audio_volume_at(s, g, __atomic_load_n(&g->count, __ATOMIC_ACQUIRE), frame);
    s->gain = s->target; s->left = 0;
    s->open = s->open_target = g->muted ? 0 : SHENG_AUDIO_GAIN_ONE; s->open_left = 0;
}

/* Takes frames from the ring at sample time frame into out, with the volume, and leaves silence in the ring. Returns the loudest sample. */
static inline uint32_t sheng_audio_take(ShengAudioVolumeState *s, const ShengAudioGain *g, int32_t *ring, uint64_t frame, int16_t *out, uint32_t frames) {
    const uint32_t count = __atomic_load_n(&g->count, __ATOMIC_ACQUIRE), open = g->muted ? 0 : SHENG_AUDIO_GAIN_ONE;
    uint32_t peak = 0;
    if (open != s->open_target) {s->open_target = open; s->open_left = SHENG_AUDIO_VOLUME_RAMP;}
    for (uint32_t i = 0; i < frames; ++i, ++frame) {
        if (!i || frame >= s->next) sheng_audio_volume_at(s, g, count, frame);
        s->gain = sheng_audio_ramp(s->gain, s->target, &s->left);
        s->open = sheng_audio_ramp(s->open, s->open_target, &s->open_left);
        const uint32_t gain = (uint32_t)((uint64_t)s->gain * s->open / SHENG_AUDIO_GAIN_ONE);
        int32_t *at = ring + (frame % SHENG_AUDIO_RING_FRAMES) * SHENG_AUDIO_OUT_CHANNELS;
        for (uint32_t c = 0; c < SHENG_AUDIO_OUT_CHANNELS; ++c) {
            const int64_t v = (int64_t)at[c] * gain / ((int64_t)SHENG_AUDIO_GAIN_ONE * SHENG_AUDIO_RING_ONE);
            const int32_t sample = (int32_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            const uint32_t loud = (uint32_t)(sample < 0 ? -sample : sample);
            at[c] = 0;
            out[i * SHENG_AUDIO_OUT_CHANNELS + c] = (int16_t)sample;
            if (loud > peak) peak = loud;
        }
    }
    return peak;
}

/* Frames whose time passed before the path was up would play one turn of the ring (1.37 s) later: silence for the half of the ring before frame.
 * The other half may already hold the start of the sound that started the path. */
static inline void sheng_audio_drop_overdue(int32_t *ring, uint64_t frame) {
    for (uint32_t i = 1; i <= SHENG_AUDIO_RING_FRAMES / 2; ++i)
        for (uint32_t c = 0; c < SHENG_AUDIO_OUT_CHANNELS; ++c)
            ring[((frame + SHENG_AUDIO_RING_FRAMES - i) % SHENG_AUDIO_RING_FRAMES) * SHENG_AUDIO_OUT_CHANNELS + c] = 0;
}

/* The record of the last sounds (kern.audio_plays): what left the ring belongs to the last play that had started when it was written (ms). */
static inline void sheng_audio_note_out(ShengAudioVolume *v, uint32_t ms, uint32_t peak, int32_t millidb) {
    const uint32_t plays = v->plays;
    for (uint32_t back = 1; back <= SHENG_AUDIO_VOLUME_PLAYS && back <= plays; ++back) {
        const uint32_t n = (plays - back) % SHENG_AUDIO_VOLUME_PLAYS;
        if ((int32_t)(ms - v->play[n].start_ms) < 0) continue;
        if (peak > v->play[n].peak_out) {v->play[n].peak_out = peak; v->play[n].millidb = millidb;}
        return;
    }
}

#endif
