// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lab images only: the last frames of the touch panel, to see what a finger really sent. It holds positions and times and nothing else, but
// positions on the keyboard are what was typed. So it is off until root asks for it (`live touch-log on SECONDS`), ends by itself, and
// turning it off empties it. Only in kernels built with UNIXNU_LIVE_ACCESS (ASTEROIDS_BENCH); shared with LiveTool.m and the host test.
//   kern.touch_log   write uint32: record for that many seconds from now, the old frames are gone; 0: off and empty. Read struct touch_log.
#ifndef ASTEROIDS_TOUCH_LOG_H
#define ASTEROIDS_TOUCH_LOG_H
#include <stdbool.h>
#include <stdint.h>

#define TOUCH_LOG_VERSION 1u
#define TOUCH_LOG_FRAMES 2048u          // 25 s of a finger that never leaves
#define TOUCH_LOG_FINGERS 10u
#define TOUCH_LOG_MAX_S 600u
enum {
    TOUCH_LOG_LATCHED = 1,              // the panel had pulsed its line since the read before: a new report
    TOUCH_LOG_CHECKSUM = 2,             // wrong checksum
    TOUCH_LOG_LEFT_OUT = 4,             // no sense in it: the fingers stayed as they were
    TOUCH_LOG_RESTARTED = 8,            // all ones: the panel's firmware has just started
};
struct touch_log_finger {
    uint8_t id, event;                  // the panel's number, from 0; 0 down, 1 up, 2 contact
    uint16_t x, y;                      // sixteenths of a panel pixel
};
struct touch_log_frame {
    uint64_t ns;                        // of mach_absolute_time, the clock of kern.bench_stats
    uint8_t flags, type, count, fingers;// count: as the panel says; fingers: how many follow
    struct touch_log_finger finger[TOUCH_LOG_FINGERS];
};
struct touch_log {
    uint32_t version, size;
    uint64_t now_ns, until_ns;          // until_ns 0: off
    uint32_t count, reserved;           // frames since it was turned on; frame n is at n % TOUCH_LOG_FRAMES
    struct touch_log_frame frame[TOUCH_LOG_FRAMES];
};

// The touch thread's side: `busy` is up while a frame is written, so that turning it off can wait and then empty it.
static inline bool touch_log_add(struct touch_log *log, uint32_t *busy, const struct touch_log_frame *f) {
    bool on = false;
    __atomic_store_n(busy, 1, __ATOMIC_SEQ_CST);
    if (f->ns < __atomic_load_n(&log->until_ns, __ATOMIC_SEQ_CST)) {
        const uint32_t n = log->count;
        log->frame[n % TOUCH_LOG_FRAMES] = *f;
        __atomic_store_n(&log->count, n + 1, __ATOMIC_RELEASE);
        on = true;
    }
    __atomic_store_n(busy, 0, __ATOMIC_SEQ_CST);
    return on;
}
// The records of a protocol v2 frame as they came, those that make no sense too.
static inline void touch_log_parse(struct touch_log_frame *f, const uint8_t *b) {
    f->type = b[1] >> 4; f->count = b[1] & 15; f->fingers = 0;
    if (f->type != 2) return;
    for (unsigned i = 0; i < f->count && i < TOUCH_LOG_FINGERS; ++i) {
        const uint8_t *r = b + 4 + 8 * i;
        f->finger[f->fingers++] = (struct touch_log_finger){(uint8_t)(r[2] >> 4), (uint8_t)(r[0] >> 6),
            (uint16_t)((r[0] & 15) << 12 | r[1] << 4 | r[4] >> 4), (uint16_t)((r[2] & 15) << 12 | r[3] << 4 | (r[4] & 15))};
    }
}
#ifdef KERNEL
#ifdef __cplusplus
extern "C" {
#endif
void touch_log_note(uint8_t flags, const uint8_t *frame);   // the touch thread, after every read
#ifdef __cplusplus
}
#endif
#endif
#endif
