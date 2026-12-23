// Host test of TouchLog.h: off means nothing is kept, the time ends it, the ring keeps the newest, and what is read from a frame.
#include <stdio.h>
#include <string.h>
#include "../../TouchLog.h"
static int failed;
#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); failed = 1; } } while (0)
int main(void) {
    static struct touch_log log;
    uint32_t busy = 0;
    struct touch_log_frame f = {.ns = 5};
    _Static_assert(sizeof(struct touch_log_frame) == 72, "the same in the kernel and the program");
    CHECK(!touch_log_add(&log, &busy, &f) && !log.count && !log.frame[0].ns && !busy);      // off
    log.until_ns = 1000000;
    for (uint64_t ns = 1; ns < 1000100; ns += 100) { f.ns = ns; CHECK(touch_log_add(&log, &busy, &f) == (ns < 1000000)); }
    CHECK(log.count == 10000 && !busy);
    for (uint32_t n = log.count - TOUCH_LOG_FRAMES; n < log.count; ++n) CHECK(log.frame[n % TOUCH_LOG_FRAMES].ns == n * 100ull + 1);
    // a real frame of the phone: finger 0 in contact at 780, 2258
    const uint8_t real[84] = {0x00, 0x21, 0x00, 0xff, 0x83, 0x0c, 0x08, 0xd2, 0x0c, 0x0b, 0x16, 0x21};
    touch_log_parse(&f, real);
    CHECK(f.type == 2 && f.count == 1 && f.fingers == 1 && f.finger[0].id == 0 && f.finger[0].event == 2 && f.finger[0].x == 780 * 16 && f.finger[0].y == 2258 * 16 + 12);
    uint8_t b[84];
    memset(b, 0xff, sizeof b); b[1] = 0x2f;                  // more than there are: ten are kept, the frame's own bytes only
    touch_log_parse(&f, b);
    CHECK(f.count == 15 && f.fingers == 10 && f.finger[9].id == 15 && f.finger[9].event == 3 && f.finger[9].x == 0xffff);
    b[1] = 0xb1; touch_log_parse(&f, b);
    CHECK(f.type == 11 && f.count == 1 && !f.fingers);
    puts(failed ? "touch log: FAILED" : "touch log: ok");
    return failed;
}
