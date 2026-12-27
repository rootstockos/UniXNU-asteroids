// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of ../ShengAudioVolume.h: the plug-in's writes, iOS's changes of the volume and the service's takes on one timeline. The service
// takes a frame 4 periods before it is heard. Where the plug-in writes is set by each case, as iOS places it anew around a key click.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ShengAudioVolume.h"

enum {PERIOD = SHENG_AUDIO_PERIOD_FRAMES, NEAR = 16400, FAR = 30731, BASE = 4 * PERIOD, LONG = 48000 * 4, END = 48000 * 2, MS = 48, CLICK = 250, LOW = -24348};
static int32_t ring[2 * SHENG_AUDIO_RING_FRAMES];
static ShengAudioGain list;
static ShengAudioVolumeState state;
static ShengAudioVolumeWriter writer;
static uint64_t zero, taken;                          // sample time of heard[0]; the next period to take
static int16_t heard[2 * LONG];
static int bad;
#define CHECK(x, ...) do {if (!(x)) {bad = 1; printf("line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n");}} while (0)

static uint32_t gain_of(double db) {return db <= -36 ? 0 : (uint32_t)(pow(10, db / 20) * SHENG_AUDIO_GAIN_ONE);}
static bool volume(int mdb, bool muted) {return sheng_audio_volume_set(&writer, &list, gain_of(mdb / 1000.0), mdb, muted, taken);}
static void start(uint64_t at, int mdb) {
    memset(ring, 0, sizeof ring); memset(&list, 0, sizeof list); memset(&state, 0, sizeof state); memset(&writer, 0, sizeof writer); memset(heard, 0, sizeof heard);
    zero = taken = at / PERIOD * PERIOD;
    volume(mdb, false);
    sheng_audio_volume_begin(&state, &list, taken);
}
// The time goes on to now (frames after zero).
static void until(uint32_t now) {
    while (taken < zero + now + BASE) {
        int16_t out[2 * PERIOD];
        sheng_audio_take(&state, &list, ring, taken, out, PERIOD);
        if (taken - zero + PERIOD <= LONG) memcpy(heard + 2 * (taken - zero), out, sizeof out);
        taken += PERIOD;
    }
}
// One write of the plug-in; at counts from zero.
static void put(uint32_t at, const float *src, uint32_t frames) {
    bool sound = false;
    for (uint32_t i = 0; i < 2 * frames; ++i) sound |= fabsf(src[i]) * 32767 >= 1;
    if (sound) sheng_audio_volume_write(&writer, &list, ring, src, zero + at, frames);
    for (uint32_t i = 0; i < 2 * frames; ++i) sheng_audio_ring_add(ring + (2 * (zero + at) + i) % (2 * SHENG_AUDIO_RING_FRAMES), src[i]);
}
static float click_at(uint32_t i) {return (float)(138.4 / 32767 * cos(i * 0.9) * exp(-(double)i / 60));}
static void click(uint32_t at, uint32_t cycle, uint32_t in) {   // in writes of cycle frames, the click in frames after the first one's start
    static float b[2 * 4096];
    for (uint32_t w = 0; w * cycle < in + CLICK; ++w) {
        for (uint32_t i = 0; i < cycle; ++i) {const uint32_t s = w * cycle + i; b[2 * i] = b[2 * i + 1] = s >= in && s < in + CLICK ? click_at(s - in) : 0;}
        put(at + w * cycle, b, cycle);
    }
}
static void level(uint32_t at, uint32_t frames, float v) {   // a loud steady sound: every step can be seen
    float b[2 * 256];
    for (uint32_t i = 0; i < 512; ++i) b[i] = v;
    for (; frames >= 256; frames -= 256, at += 256) put(at, b, 256);
}
static int most(uint32_t from, uint32_t to) {int m = 0; for (uint32_t i = 2 * from; i < 2 * to; ++i) if (abs(heard[i]) > m) m = abs(heard[i]); return m;}
static int step(uint32_t from, uint32_t to) {int m = 0; for (uint32_t i = from + 1; i < to; ++i) {const int d = abs(heard[2 * i] - heard[2 * i - 2]); if (d > m) m = d;} return m;}
static void whole(const char *name, uint32_t at) {           // the click left at full level, every sample as at 0 dB before
    CHECK(most(at, at + CLICK) == 138, "%s: the click leaves at %d, not at 138", name, most(at, at + CLICK));
    for (uint32_t i = 0; i < CLICK; ++i) if (heard[2 * (at + i)] != (int)(click_at(i) * 32767.0f)) {CHECK(0, "%s: sample %u changed", name, i); return;}
}

int main(void) {
    const uint64_t begins[] = {48000ull * 600, (1ull << 32) - 5000, 65536ull * 40000 - 480};
    const uint32_t ahead[] = {NEAR, 17400, 21500, FAR}, cycles[] = {256, 512, 1024};
    for (unsigned b = 0; b < 3; ++b) {
        // The sound path runs, silent, since Spotlight opened: writes of 1024 frames, NEAR or up to FAR ahead. Then a letter.
        for (unsigned run = 0; run < 4; ++run) for (unsigned then = 0; then < 4; ++then) for (unsigned c = 0; c < (b ? 1 : 3); ++c) for (uint32_t in = 0; in < 1024; in += 187) {
            static const float silence[2 * 1024];
            const uint32_t key = 48000 + in, at = key + 53 * MS + ahead[then];
            // Seen on the phone: volume at 0 ms, last silent write until 15 ms, the click at 53 ms, placed as near, further on or back.
            start(begins[b], LOW);
            for (uint32_t now = 0; now < key + 15 * MS; now += 1024) {until(now); if (now >= key && writer.gain != SHENG_AUDIO_GAIN_ONE) volume(0, false); put(now + ahead[run], silence, 1024);}
            volume(0, false);
            until(key + 53 * MS); click(at, cycles[c], in % cycles[c]);
            until(END - PERIOD); whole("volume before the click", at + in % cycles[c]);
            CHECK(!most(0, at + in % cycles[c]) && !most(at + in % cycles[c] + CLICK, END - PERIOD), "volume before the click: something beside it");

            // Seen in another start: the click first, the volume 12 ms later; and later still, as long as the click has not begun to leave.
            for (uint32_t late = 12; late <= 280; late += 134) {
                start(begins[b], LOW);
                for (uint32_t now = 0; now < key; now += 1024) {until(now); put(now + ahead[run], silence, 1024);}
                until(key); click(key + ahead[then], cycles[c], in % cycles[c]);
                put(key + 1024 + ahead[(then + run) % 4], silence, 256);       // and iOS places its silence anew before the volume comes
                until(key + late * MS); volume(0, false);
                until(END - PERIOD); whole("volume after the click", key + ahead[then] + in % cycles[c]);
            }
            if (bad) return 1;
        }

        // Music that ended in silence keeps its volume when the rise belongs to the click after it, whichever comes first; the click keeps its own
        // when the keyboard goes right after it.
        for (uint32_t gap = 480; gap <= 9600; gap += 480) for (int first = 0; first < 2; ++first) {
            start(begins[b], LOW);
            uint32_t now = 0; for (; now < 25600; now += 256) {until(now); level(now + NEAR, 256, 0.25f);}
            const uint32_t end = now + NEAR;
            if (first) volume(0, false);
            click(end + gap, 256, 0);
            if (!first) volume(0, false);
            volume(-18000, false);
            until(80000);
            CHECK(most(0, end) == (int)(0.25f * 32767 * gain_of(-24.348) / SHENG_AUDIO_GAIN_ONE), "older sound: %d, it got the new volume", most(0, end));
            whole("click after older sound", end + gap);
            level(100096, 512, 0.25f); until(120000);
            CHECK(abs(most(100096, 100608) - (int)(0.25f * 32767 * 0.12589)) <= 1, "after the fall: %d", most(100096, 100608));
        }
        // The limit: a short sound handed over less than about 0.3 s before the rise cannot be told from a click whose rise comes late. It rises too.
        start(begins[b], LOW); click(NEAR, 256, 0); until(100 * MS); volume(0, false); click(NEAR + 150 * MS, 256, 0); until(40000);
        whole("short sound before the rise", NEAR); whole("click after a short sound", NEAR + 150 * MS);
        if (bad) return 1;

        // Music that is playing: a rise holds from the next write, as a ramp; what was written before keeps its volume.
        start(begins[b], -30000);
        for (uint32_t now = 0; now < 100000; now += 256) {
            until(now); if (now == 25600) volume(0, false); if (now == 40960) volume(-6000, false); if (now == 41216) volume(-20000, false); if (now == 51200) volume(-3000, false);
            level(now + NEAR, 256, 0.6f);
        }
        const int low = heard[2 * 25000], top = heard[2 * (25600 + NEAR + 5000)];
        CHECK(top == (int)(0.6f * 32767) && low > 500 && low < 700, "music: %d before, %d after the rise", low, top);
        CHECK(heard[2 * (25600 + NEAR - 1)] == low, "music before the rise got the new volume");
        CHECK(heard[2 * (25600 + NEAR + 480)] == top, "the rise needs more than 10 ms");
        CHECK(step(NEAR + 500, 90000) <= 45, "a step of %d in one sample: a click", step(NEAR + 500, 90000));

        // Music that has just begun, 100 ms before the rise, gets it whole; one that has begun to leave the ring only from the next write.
        for (int left = 0; left < 2; ++left) {
            start(begins[b], LOW);
            const uint32_t rise = left ? 19200 : 4864;
            for (uint32_t now = 0; now < 60000; now += 256) {until(now); if (now == rise) volume(0, false); level(now + NEAR, 256, 0.6f);}
            const int begin = heard[2 * (NEAR + 100)], old = heard[2 * (rise + NEAR - 1)];
            CHECK(left ? begin > 1000 && begin < 1300 && old == begin : begin == (int)(0.6f * 32767) && old == begin, "music that began %s: %d, %d", left ? "long before" : "just before", begin, old);
            CHECK(step(NEAR + 1, 59000) <= 45, "music that began: a step of %d", step(NEAR + 1, 59000));
        }

        // The mute works at once on what is in the ring, without a step; what was written muted stays silent, later sound comes back.
        start(begins[b], -6000);
        uint32_t mute = 0;
        for (uint32_t now = 0; now < 90000; now += 256) {until(now); if (now == 30720) {mute = (uint32_t)(taken - zero); volume(-6000, true);} if (now == 51200) volume(-6000, false); level(now + NEAR, 256, 0.6f);}
        CHECK(most(mute - 480, mute) > 9000, "silent before the mute");
        CHECK(!most(mute + 480, 51200 + NEAR), "not silent 10 ms after the mute: %d", most(mute + 480, 51200 + NEAR));
        CHECK(most(51200 + NEAR + 480, 51200 + NEAR + 600) > 9000, "silent after the mute ended");
        CHECK(step(NEAR + 500, 89000) <= 45, "a step of %d at the mute", step(NEAR + 500, 89000));

        // Held volume: what the plug-in did itself before, to one step; at 0 dB exactly.
        for (int db = -36; db <= 0; db += 6) {
            static float noise[2 * 9984];
            srand(7); for (uint32_t i = 0; i < 2 * 9984; ++i) noise[i] = (float)(rand() % 65536 - 32768) / 32767;
            start(begins[b], db * 1000); for (uint32_t w = 0; w < 39; ++w) put(NEAR + 256 * w, noise + 512 * w, 256);
            until(30000);
            const float g = db <= -36 ? 0 : powf(10, db / 20.0f); int off = 0;
            for (uint32_t i = 0; i < 2 * 9984; ++i) {const float v = noise[i] * g * 32767; const int d = abs(heard[2 * NEAR + i] - (int)(v < -32768 ? -32768 : v > 32767 ? 32767 : v)); if (d > off) off = d;}
            CHECK(off <= (db < 0 && db > -36), "held at %d dB: %d steps beside", db, off);
        }

        // The delay: a sample leaves at the sample time it was written for, once.
        {
            static float one[2 * 256]; one[2 * 77] = 0.5f;
            start(begins[b], 0); put(20000, one, 256); until(LONG - PERIOD);
            CHECK(heard[2 * 20077] == 16383 && !most(0, 20077) && !most(20078, LONG - PERIOD), "the sample left somewhere else or twice");
        }

        // The path starts while the sound that starts it is already in the ring; frames whose time is over are dropped.
        start(begins[b], 0);
        sheng_audio_ring_add(ring + 2 * ((zero + 15000) % SHENG_AUDIO_RING_FRAMES), 0.25f);
        sheng_audio_ring_add(ring + 2 * ((zero - 1) % SHENG_AUDIO_RING_FRAMES), 0.5f);
        sheng_audio_ring_add(ring + 2 * ((zero - 9000) % SHENG_AUDIO_RING_FRAMES), 0.5f);
        sheng_audio_drop_overdue(ring, zero);
        until(100000);
        CHECK(heard[2 * 15000] == 8191, "the start of the sound is gone: %d", heard[2 * 15000]);
        CHECK(most(0, 95000) == 8191, "old sound");
    }

    // Two sounds that are only too loud together at full volume are not cut at -12 dB; at 0 dB they are, without going round.
    for (int db = -12; db <= 0; db += 12) {
        int16_t out[2]; const int want = db ? (int)(1.8 * 32767 * pow(10, -0.6)) : 32767;
        start(0, db * 1000); sheng_audio_ring_add(ring, 0.9f); sheng_audio_ring_add(ring, 0.9f);
        sheng_audio_take(&state, &list, ring, 0, out, 1);
        CHECK(abs(out[0] - want) <= 1 && !out[1], "two sounds at %d dB: %d, not %d", db, out[0], want);
    }
    {
        int32_t at = 0; for (int i = 0; i < 9; ++i) sheng_audio_ring_add(&at, 1e9f);
        CHECK(at == INT32_MAX, "the ring went round"); sheng_audio_ring_add(&at, NAN); CHECK(at == INT32_MAX, "not a number");
        at = 0; for (int i = 0; i < 9; ++i) sheng_audio_ring_add(&at, -1e9f);
        CHECK(at == -INT32_MAX, "the ring went round below");
    }

    // A slider drawn over music with a change for each write, 0.64 s ahead: more entries than fit. The last one counts, and nothing clicks.
    start(48000, 0);
    for (uint32_t now = 0; now < 120000; now += 256) {until(now); if (now < 76800) volume(-20000 + (int)(now / 256 % 40) * 500, false); if (now == 76800) volume(-6000, false); level(now + FAR, 256, 0.6f);}
    CHECK(state.gain == gain_of(-6) && state.millidb == -6000, "after many changes: gain %u", state.gain);
    CHECK(step(FAR + 500, 119000) <= 45, "a step of %d under the slider", step(FAR + 500, 119000));
    // Never louder than 0 dB, and no wrong turn, whatever the page says.
    sheng_audio_volume_hold(&list, 0, 0xffffffffu, 0); until(121000);
    CHECK(state.target == SHENG_AUDIO_GAIN_ONE, "louder than 0 dB");
    list.count += 1000; list.change[5].frame = ~0ull; until(130000);

    // The record: each play gets its own loudest sample and the volume it left with; the end of a play is not counted for the next.
    ShengAudioVolume v; memset(&v, 0, sizeof v);
    sheng_audio_note_out(&v, 5, 9, 0);
    v.plays = 12; for (uint32_t i = 2; i < 12; ++i) v.play[i % SHENG_AUDIO_VOLUME_PLAYS].start_ms = 1000 * i;
    sheng_audio_note_out(&v, 11001, 138, -1); sheng_audio_note_out(&v, 11500, 137, -2); sheng_audio_note_out(&v, 10999, 700, -3); sheng_audio_note_out(&v, 1999, 999, -4);
    CHECK(v.play[1].peak_out == 138 && v.play[1].millidb == -1 && v.play[0].peak_out == 700 && v.play[0].millidb == -3 && !v.play[2].peak_out, "the record is wrong");
    if (!bad) puts("audio volume: ok");
    return bad;
}
