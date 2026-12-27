/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The interface between the sheng audio service (AudioProbe.cpp, IOKit class ShengAudio) and the audio server plug-in that iOS loads
 * (hal/ShengAudioPlugIn.c). The plug-in opens the service, maps three memory types and starts and stops each direction.
 *
 * Memory type 0 is the control page; 1 the playback ring; 2 the capture ring. Rings hold interleaved samples, ring_frames frames each: the
 * capture ring 16-bit ones, the playback ring 32-bit ones in 1/256 of a 16-bit step, before the volume (ShengAudioVolume.h). Sample time t
 * lives at frame t % ring_frames. Sample time 0 of a direction is the frame the DSP plays (or
 * captures) at host time anchor_host of that direction; one frame lasts ticks_per_frame_q32 / 2^32 host ticks. The anchors are set
 * once, when the service starts, so one timeline holds for the whole boot; the service clears each playback period once it has taken it. The service consumes
 * playback frames lead_frames ahead of the play position and fills capture frames lead_frames behind it, so the plug-in writes at least
 * lead_frames ahead and reads at least lead_frames behind. */
#ifndef SHENG_AUDIO_ABI_H
#define SHENG_AUDIO_ABI_H
#include <stdint.h>

#define SHENG_AUDIO_CLASS "ShengAudio"
#define SHENG_AUDIO_MAGIC 0x53484155u        /* 'SHAU' */
#define SHENG_AUDIO_VERSION 3u                /* 3: the playback ring holds 32-bit samples before the volume, which the service applies */
#define SHENG_AUDIO_RATE 48000u
#define SHENG_AUDIO_OUT_CHANNELS 2u
#define SHENG_AUDIO_IN_CHANNELS 1u
#define SHENG_AUDIO_PERIOD_FRAMES 480u        /* 10 ms */
#define SHENG_AUDIO_RING_FRAMES 65536u        /* 1.37 s: room for the 300 ms lead and the audio server's late IO cycles */

enum {ShengAudioMemoryControl = 0, ShengAudioMemoryOutput = 1, ShengAudioMemoryInput = 2};
enum {ShengAudioStartOutput = 0, ShengAudioStopOutput = 1, ShengAudioStartInput = 2, ShengAudioStopInput = 3};
/* Scalar input: the address of CoreAudio's host clock frequency constant in the caller (24 MHz, the timer of Apple's chips); the service
 * sets it to this board's timer frequency. */
enum {ShengAudioSetHostClock = 4};
enum {ShengAudioOutputRunning = 1u << 0, ShengAudioInputRunning = 1u << 1, ShengAudioOutputReady = 1u << 2, ShengAudioInputReady = 1u << 3};

typedef struct {
    uint32_t magic, version;
    uint32_t rate, out_channels, in_channels, period_frames, ring_frames, lead_frames;
    volatile uint32_t state;                 /* ShengAudio*Running / *Ready bits */
    uint32_t reserved0;
    uint64_t ticks_per_frame_q32;            /* host ticks per frame, 32.32 fixed point */
    volatile uint64_t out_anchor_host, in_anchor_host;
    volatile uint64_t out_frames, in_frames; /* frames the service consumed / produced so far */
    volatile uint32_t out_late, in_late;     /* periods the service had to send or deliver without fresh data */
    volatile uint32_t out_seq, in_seq;       /* incremented around anchor updates (odd while writing) */
    volatile uint64_t out_written;           /* the plug-in: the sample time after the last frame it wrote */
    volatile uint64_t in_written;            /* the service: the sample time after the last captured frame in the ring */
    volatile uint64_t out_written_host;      /* the plug-in: host time of its last write */
    volatile uint32_t out_holes;             /* the service: written periods that held a run of 64 or more silent frames */
    volatile uint64_t out_taken;             /* the service: the next frame it takes from the playback ring */
} ShengAudioControl;

/* The volume for the service to apply (ShengAudioVolume.h): from which frame on which gain holds, entry n at n % SHENG_AUDIO_GAIN_CHANGES. A newer
 * entry goes before an older one for every frame it holds for. A slider drawn over music adds one with each write; if more are ahead than fit, the
 * steps get coarser. */
#define SHENG_AUDIO_RING_ONE 256              /* one 16-bit step in the playback ring */
#define SHENG_AUDIO_GAIN_ONE (1u << 24)       /* the gain of 0 dB, the most there is */
#define SHENG_AUDIO_GAIN_OFFSET 1024u
#define SHENG_AUDIO_GAIN_CHANGES 60u
typedef struct {
    volatile uint32_t count, muted;
    uint64_t reserved;
    struct {volatile uint64_t frame; volatile uint32_t gain; volatile int32_t millidb;} change[SHENG_AUDIO_GAIN_CHANGES];
} ShengAudioGain;

/* When sounds and changes of the volume meet, so that a change that misses its sound shows by how much. Written by the plug-in only; ms since boot.
 * loud, entry n belongs to entry n of ShengAudioVolume.play: when its loudest sample was written and is heard. set: iOS sets the volume or the
 * mute; heard_ms: when the furthest frame written until then is heard. hold: the entries of ShengAudioGain: when they were made, the moment of
 * hearing they hold from, and whether a sound was written (0) or a rise reached back to one (1). */
#define SHENG_AUDIO_TIMING_OFFSET 512u
#define SHENG_AUDIO_TIMING_SETS 8u
#define SHENG_AUDIO_TIMING_HOLDS 8u
typedef struct {
    struct {volatile uint32_t written_ms, heard_ms;} loud[10];
    volatile uint32_t sets, holds;
    struct {volatile uint32_t ms, heard_ms; volatile int32_t millidb; volatile uint32_t muted;} set[SHENG_AUDIO_TIMING_SETS];
    struct {volatile uint32_t ms, from_ms; volatile int32_t millidb; volatile uint32_t back;} hold[SHENG_AUDIO_TIMING_HOLDS];
} ShengAudioTiming;

/* Second half of the control page: the plug-in records what the audio server asked for and it does not answer (selector, object id
 * << 24 | scope fourcc's first byte), so the kernel log names them without the unified log. */
#define SHENG_AUDIO_DIAG_OFFSET 2048u
#define SHENG_AUDIO_DIAG_SLOTS 32u
typedef struct {
    volatile uint32_t count, loads;
    volatile uint32_t selector[SHENG_AUDIO_DIAG_SLOTS], where[SHENG_AUDIO_DIAG_SLOTS];
    volatile uint32_t volume_milli, volume_sets;  /* the output volume (scalar x 1000) and how often the audio server set it */
    volatile uint32_t mix_peak;                   /* the largest output sample before the volume, x 32767 */
    volatile uint32_t in_misses;                  /* input reads that asked for frames the service had not captured yet */
    /* How far ahead of the play position the audio server writes (output time minus now, frames) and how far behind it reads, the
     * least and most of each, and the frames of the last write. */
    volatile int32_t ahead_min, ahead_max, behind_min, behind_max;
    volatile uint32_t io_frames, writes;
    /* Writes that began inside frames already written (another IO context of the audio server mixing into the same ring), and the most
     * frames such a write went back. */
    volatile uint32_t overlaps, overlap_max;
    /* Every frame written; writes that began past the end of the one before (a skipped stretch) and the frames skipped; the time from
     * one write to the next in buckets below 15, 25, 40, 80 and 160 ms and above (one IO cycle of 1024 frames is 21.3 ms). */
    volatile uint32_t frames_total, gaps, gap_frames;
    volatile uint32_t interval[6];
    volatile uint64_t last_end, last_host;
    volatile int32_t skew_min, skew_max;          /* the audio server's current sample time minus the timeline's, least and most */
    /* The audio server's IO thread as the plug-in sees it: current and base priority, scheduling policy, whether it has a time constraint
     * and that constraint's period, computation and constraint (host ticks); the lowest current priority seen. */
    volatile int32_t io_pri, io_base, io_policy, io_tc, io_pri_min;
    volatile uint32_t io_period, io_computation, io_constraint;
    /* CoreAudio's host clock frequency (Hz) after the plug-in asked the service to set it, and that request's result (0 done, -1 the
     * constant was not found, else the kernel's return). */
    volatile uint32_t host_clock;
    volatile int32_t host_clock_result;
} ShengAudioDiag;
/* After it, every distinct property access in the order the audio server made it: selector, then object << 24 | scope's first byte << 16 |
 * kind (1 set, 0 get) | 2 if it failed. */
#define SHENG_AUDIO_TRACE_OFFSET 2560u
#define SHENG_AUDIO_TRACE_SLOTS 128u
typedef struct {
    volatile uint32_t count;
    volatile uint32_t entry[SHENG_AUDIO_TRACE_SLOTS][2];
} ShengAudioTrace;
/* After that, the output volume as the audio server uses it: every change of the volume and of the mute, and every stretch of playback
 * with the peaks before and after the volume. Times are ms since boot. The service fills in peak_out, and with it millidb, where the sound
 * leaves the ring; millidb is the volume at the start until then. */
#define SHENG_AUDIO_VOLUME_OFFSET 3648u
#define SHENG_AUDIO_VOLUME_EVENTS 20u
#define SHENG_AUDIO_VOLUME_PLAYS 10u
#define SHENG_AUDIO_VOLUME_MUTED 1            /* event values above 0: the mute control set to on or off; others are thousandths of a dB */
#define SHENG_AUDIO_VOLUME_UNMUTED 2
typedef struct {
    volatile uint32_t element;               /* the element the volume control answers for */
    volatile int32_t millidb;                /* the volume in use */
    volatile uint32_t mute_sets, muted;
    volatile uint32_t events, plays;         /* how many so far; the last ones are kept, entry n at n % slots */
    struct {volatile uint32_t ms; volatile int32_t value;} event[SHENG_AUDIO_VOLUME_EVENTS];
    struct {volatile uint32_t start_ms, end_ms, peak_mix, peak_out; volatile int32_t millidb;} play[SHENG_AUDIO_VOLUME_PLAYS];
} ShengAudioVolume;
_Static_assert(sizeof(ShengAudioControl) <= SHENG_AUDIO_TIMING_OFFSET, "the control data reach into the timing");
_Static_assert(sizeof(((ShengAudioTiming *)0)->loud) / sizeof(((ShengAudioTiming *)0)->loud[0]) == SHENG_AUDIO_VOLUME_PLAYS, "one entry for each play");
_Static_assert(SHENG_AUDIO_TIMING_OFFSET + sizeof(ShengAudioTiming) <= SHENG_AUDIO_GAIN_OFFSET, "the timing reaches into the volume");
_Static_assert(SHENG_AUDIO_GAIN_OFFSET + sizeof(ShengAudioGain) <= SHENG_AUDIO_DIAG_OFFSET, "the volume reaches into the diagnostics");
_Static_assert(SHENG_AUDIO_DIAG_OFFSET + sizeof(ShengAudioDiag) <= SHENG_AUDIO_TRACE_OFFSET, "the diagnostics reach into the trace");
_Static_assert(SHENG_AUDIO_TRACE_OFFSET + sizeof(ShengAudioTrace) <= SHENG_AUDIO_VOLUME_OFFSET, "the trace reaches into the volume record");
_Static_assert(SHENG_AUDIO_VOLUME_OFFSET + sizeof(ShengAudioVolume) <= 4096, "the volume record does not fit the control page");

#endif
