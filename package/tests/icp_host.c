/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* IcpWire.c and IcpPicture.c against a stand-in for the image processor's firmware, which finds everything as the real one has to: through the addresses in the
 * registers. */
#include "IcpPicture.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do {++checks; if (!(x)) {printf("icp: line %d: %s\n", __LINE__, #x); exit(1);}} while (0)

enum mode {Good, Silent, Refuses, InitFails, NoInit, WrongPing, BadSize, BadIndex, Bites, Stray, LongLog, Modes};
enum fault {Fine, NoSession, ConfigFails, WantsMuch, FrameFails, NoPicture, PictureBites, OnePixel, OneLess, Overruns, LostStrip, WrongAnswer, StaysOpen};
static struct {
    enum mode mode;
    uint32_t memory[IcpMemory / 4], gp[IcpGps], mask, raw, pending, cleared, slept, lines, dog[2];
    char line[200];
    enum fault fault;
    uint32_t orders[IcpOrders / 4], pixels[IcpPixels / 4], open, wants, steps, width, height;
} f;

static uint32_t *seen(uint32_t iova) {CHECK(iova >= ICP_UNCACHED && iova < ICP_UNCACHED + IcpMemory && !(iova & 3)); return &f.memory[(iova - ICP_UNCACHED) / 4];}
static uint32_t *header(unsigned ring)
{
    const uint32_t *table = seen(f.gp[6]);
    CHECK(table[0] == 0xffffffff && table[1] == 0xf08 && table[2] == 0x18 && table[3] == 0x3bc && table[4] == 3 && table[5] == 3);
    uint32_t *h = seen(f.gp[6] + table[2] + ring * table[3]);
    CHECK(h[0x3c / 4] == 1 && h[0xbc / 4] == ring && h[0xfc / 4] == (ring == 2 ? 0x6400 : 0x800) && !h[0x13c / 4]);
    return h;
}
static void put(unsigned ring, const uint32_t *packet, uint32_t words)
{
    uint32_t *h = header(ring), *to = seen(h[0x7c / 4]);
    for (uint32_t i = 0; i < words; ++i) {
        to[h[0x37c / 4]] = packet[i];
        h[0x37c / 4] = (h[0x37c / 4] + 1) % h[0xfc / 4];
    }
    f.pending |= IcpIrqMessage;
}
static void say_log(const char *text)
{
    uint32_t packet[80] = {0, IcpMsgLog, 1, (uint32_t)strlen(text) + 1};
    CHECK(strlen(text) < 290);
    memcpy(packet + 6, text, strlen(text) + 1);
    packet[0] = (6 + ((uint32_t)strlen(text) + 4) / 4) * 4;
    put(2, packet, packet[0] / 4);
}
/* The addresses in the orders: whole, and inside what the hardware reaches. */
static uint32_t *reach(uint32_t iova, uint32_t size)
{
    CHECK(!(iova & 3) && size);
    if (iova >= ICP_PIXELS) {CHECK(iova + size <= ICP_PIXELS + IcpPixels); return &f.pixels[(iova - ICP_PIXELS) / 4];}
    CHECK(iova >= ICP_ORDERS && iova + size <= ICP_ORDERS + IcpOrders);
    return &f.orders[(iova - ICP_ORDERS) / 4];
}
static uint32_t half_at(const uint32_t *at, uint32_t offset) {return at[offset / 4] >> 8 * (offset & 2) & 0xffff;}
static void picture(const uint32_t *order)
{
    const uint32_t *frame = reach(order[9], IcpFrameSize), *settings = reach(frame[6], IcpSettingsSize), *strips = reach(frame[7], IcpStripsHead);
    const uint32_t *programs = reach(frame[8], 8);
    CHECK(frame[0] == 1 && frame[1] && frame[5] == f.wants && frame[0x30 / 4] == 1 && !programs[1]);
    reach(frame[4], frame[5]);
    for (unsigned i = 0; i < IcpSettingsSize / 4; ++i) CHECK(!settings[i] || i == 0x30c / 4 || i == 0x314 / 4 || i == 0x3cc / 4);
    const uint32_t *pass = strips + 2, *strip = pass + pass[0x194 / 4] / 4, count = half_at(strips, 0), lines = f.height, line = f.width * 5 / 4;
    CHECK(count && count <= half_at(strips, 2) && strips[1] == 1 && strip == strips + IcpStripsHead / 4 && half_at(pass, 0x190) == count);
    reach(frame[7], IcpStripsHead + count * IcpStripSize);
    CHECK(half_at(pass, 2) == lines - 1 && half_at(pass, 10) == lines - 1 && pass[0x5c / 4] == 1 && half_at(pass, 0x62) == lines - 1);
    const uint32_t *set = frame + 0x34 / 4;
    for (unsigned i = 0; i < 60; ++i) CHECK(!set[i] || i == 0 || i == 5 || i == 55);
    const uint8_t *from = (uint8_t *)reach(set[0], line * lines);
    uint8_t *to = (uint8_t *)reach(set[5], line * lines);
    CHECK((from < to ? to - from : from - to) >= (long)(line * lines));
    reach(set[55], 0x8000);
    /* 0 to 1023 in public MIPI order: the high bits of four pixels, then their low ones */
    for (uint32_t x = 0; x < 8; ++x) CHECK((uint32_t)(from[line + x / 4 * 5 + x % 4] << 2 | (from[line + x / 4 * 5 + 4] >> 2 * (x % 4) & 3)) == icp_picture_pixel(x, 1));
    /* Strip by strip, from the right: each begins where the one before ends, and copies only its own part. */
    uint32_t edge = f.width, area = 0;
    for (uint32_t i = 0; i < count; ++i, strip += IcpStripSize / 4) {
        const uint32_t left = half_at(strip, 0), right = half_at(strip, 2) + 1, wide = right - left;
        CHECK(right == edge && left < right && !(left & 3) && !(wide & 3) && wide <= IcpStripWidth);
        CHECK(half_at(strip, 8) == left && half_at(strip, 10) == right - 1 && strip[0x1c / 4] == ((left == 0) | (uint32_t)(right == f.width) << 8));
        CHECK(strip[0x5c / 4] == 1 && !half_at(strip, 0x60) && half_at(strip, 0x62) == wide - 1 && strip[0x2e8 / 4] == wide * lines);
        edge = left;
        area += strip[0x2e8 / 4];
        if (f.fault == LostStrip && i == 1) continue;
        for (uint32_t y = 0; y < lines - (f.fault == OneLess); ++y) memcpy(to + y * line + left / 4 * 5, from + y * line + left / 4 * 5, wide / 4 * 5);
    }
    CHECK(!edge && area == f.width * lines);
    if (f.fault == OnePixel) to[line * 7 + 5] ^= 4;              /* row 7, pixel 4: 16 off */
    if (f.fault == Overruns) to[line * lines] ^= 1;
}
static void session(uint32_t *p)
{
    if (p[1] == IcpCmdCreate) {
        CHECK(p[0] == 0x1c && p[2] == 1 && !f.open);
        const uint32_t ack[8] = {32, IcpMsgCreated, f.fault == NoSession ? 2 : 0, 0x77, p[3], p[4], p[5], p[6]};
        f.open = f.fault != NoSession;
        put(1, ack, 8);
        return;
    }
    CHECK(f.open && p[7] == 1 && p[8] == 0x77 && p[2] == p[3]);
    uint32_t ack[12] = {0x30, p[1] == IcpCmdDirect ? IcpMsgDirect : IcpMsgIndirect, p[2], p[3], p[4], p[5], p[6]};
    if (p[2] == IcpBpsConfig) {
        const uint32_t *c = reach(p[9], IcpConfigSize);
        CHECK(p[0] == 0x28 && p[1] == IcpCmdIndirect && f.steps++ == 0);
        for (unsigned i = 0; i < IcpConfigSize / 4; ++i) {
            const uint32_t n = i % 24, want = i >= 48 ? 0 : n == 0 ? 2 : n == 1 ? f.width : n == 2 ? f.height : n == 16 ? f.width * 5 / 4 : n == 17 ? f.height : 0;
            CHECK(c[i] == want);
        }
        f.wants = f.fault == WantsMuch ? IcpOrders : 0x100000;      /* as on the phone */
        ack[8] = f.fault == ConfigFails ? 6 : 0;
        ack[9] = f.wants;
        ack[10] = 0x8000;
    } else if (p[2] == IcpBpsFrame) {
        CHECK(p[0] == 0x28 && p[1] == IcpCmdIndirect && f.steps++ == 1);
        if (f.fault == NoPicture) return;
        if (f.fault == PictureBites) {f.pending |= IcpIrqBite; return;}
        if (f.fault == FrameFails) ack[7] = 11;
        else picture(p);
        if (f.fault == WrongAnswer) ack[3] ^= 1;
    } else {
        CHECK(p[2] == IcpBpsDestroy && p[0] == 0x2c && p[1] == IcpCmdDirect);
        f.open = 0;
        ack[8] = f.fault == StaysOpen;
    }
    put(1, ack, 12);
}
static void doorbell(void)
{
    uint32_t *h = header(0), *from = seen(h[0x7c / 4]);
    while (h[0x33c / 4] != h[0x37c / 4]) {
        uint32_t p[16] = {0};
        const uint32_t words = from[h[0x33c / 4]] / 4;
        CHECK(words >= 2 && words <= 16);
        for (uint32_t i = 0; i < words; ++i) {p[i] = from[h[0x33c / 4]]; h[0x33c / 4] = (h[0x33c / 4] + 1) % h[0xfc / 4];}
        if (p[1] == 0x10001) {
            CHECK(p[0] == 8);
            const uint32_t done[13] = {52, 0x20001, f.mode == InitFails ? 1 : 0, 1, 4, 0x02000001, 0x680, 1, 0x20000000, 0, 0, 0, 0};
            const uint32_t event[6] = {24, 0x20008, 0, 0, 0, 0}, bad[2] = {4000, 0x20001};
            say_log("hello from the stand-in");
            if (f.mode == LongLog) for (unsigned i = 0; i < 100; ++i) say_log("0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789"
                "012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789");
            if (f.mode == Stray) put(1, event, 6);
            if (f.mode == Bites) {f.pending |= IcpIrqBite; memcpy(seen(f.gp[10]) + 1, "assert in icp.c\n", 17);}
            else if (f.mode == BadSize) put(1, bad, 2);
            else if (f.mode == BadIndex) header(1)[0x37c / 4] = 0x800;
            else if (f.mode != NoInit) put(1, done, 13);
        } else if (p[1] == 0x10003) {
            CHECK(p[0] == 24 && p[2] == 1 && p[3] == 1 && p[4] == 0x1c && p[5] == 1);
        } else if (p[1] >> 24) {
            session(p);
        } else {
            CHECK(p[1] == 0x10005 && p[0] == 16);
            p[1] = 0x20006;
            if (f.mode == WrongPing) p[2] ^= 1;
            put(1, p, 4);
        }
    }
}
static uint32_t reg_read(void *c, uint32_t region, uint32_t at)
{
    (void)c;
    if (region == IcpCsr) {CHECK(at >= 0x20 && at < 0x80); return f.gp[(at - 0x20) / 4];}
    CHECK(region == IcpIrq);
    if (at == 0xc) return f.pending & f.mask;
    CHECK(at == 0x128);
    return 0;
}
static void reg_write(void *c, uint32_t region, uint32_t at, uint32_t value)
{
    (void)c;
    if (region == IcpCsr) {
        CHECK(at >= 0x20 && at < 0x80);
        const unsigned n = (at - 0x20) / 4;
        CHECK(n != 1 && n != 3 && n != 9);                       /* the firmware's own */
        f.gp[n] = value;
        if (n != 2) return;
        CHECK(value == 1 && f.gp[4] == 0x4800000 && f.gp[5] == 0xfc00000 && f.gp[7] == 0x14400000 && f.gp[8] == 0x101000 && f.gp[11] == 0x14b00000 &&
              f.gp[12] == 0x100000 && f.gp[13] == 0x14c00000 && f.gp[14] == 0xea300000 && f.gp[17] == 0x14400000 && f.gp[18] == 0x700000);
        CHECK(*seen(f.gp[10]) == 0x1000);
        for (unsigned ring = 0; ring < 3; ++ring) {
            const uint32_t *h = header(ring);
            seen(h[0x7c / 4] + h[0xfc / 4] * 4 - 4);
            CHECK(h[0x7c / 4] >= f.gp[7] + f.gp[8] && !(h[0x7c / 4] & 4095));       /* not in the heap */
            CHECK(h[0x1bc / 4] == 1 && h[0x1fc / 4] == (ring == 2 ? 1024 : 1) && h[0x23c / 4] == (ring != 2) && !h[0x33c / 4] && !h[0x37c / 4]);
        }
        f.gp[1] = 0x12345678;
    } else if (region == IcpIrq) {
        if (at == 0) f.mask = value;
        else if (at == 4) f.cleared = value;
        else if (at == 0x10) {CHECK(value == 2); f.pending &= ~f.cleared;}
        else {CHECK(at == 0x124 && value == 1); doorbell();}
    } else {
        CHECK(region == IcpWatchdog && (at == 8 || at == 0xc));
        f.dog[at == 0xc] = value + 1;
    }
}
static void nap(void *c, unsigned ms)
{
    (void)c;
    f.slept += ms;
    if (f.gp[2] && f.slept >= 3 && f.mode != Silent) f.gp[3] = f.mode == Refuses ? 2 : 1;
}
static void say(void *c, const char *name) {(void)c; CHECK(name && *name);}
static void line(void *c, const char *text) {(void)c; ++f.lines; snprintf(f.line, sizeof f.line, "%s", text);}
static const struct icp_io io = {NULL, reg_read, reg_write, nap, say, line, f.memory};

static struct icp_state run(enum mode mode, int expected)
{
    struct icp_state s = {0};
    memset(&f, 0, sizeof f);
    f.mode = mode;
    icp_prepare(&io);
    CHECK(icp_hello(&io, &s) == expected && s.error == expected);
    return s;
}
static struct icp_picture take_of(const struct icp_shape *shape, enum fault fault, int expected, int step)
{
    struct icp_picture p = {0};
    struct icp_state s = run(Good, 0);
    f.fault = fault;
    f.width = shape->width;
    f.height = shape->height;
    CHECK(icp_picture(&io, &s, f.orders, f.pixels, shape, &p) == expected && p.error == expected && p.step == step && !s.error && !f.mask);
    return p;
}
static struct icp_picture take(enum fault fault, int expected, int step) {return take_of(&icp_small, fault, expected, step);}
static void pictures(void)
{
    const uint32_t all = 320 * 240;
    uint32_t seen_values = 0, same = 0;
    static uint8_t value[1024];
    for (uint32_t y = 0; y < 240; ++y) for (uint32_t x = 0; x < 320; ++x) {
        const uint32_t v = icp_picture_pixel(x, y);
        CHECK(v < 1024);
        seen_values += !value[v]++;
        same += x && v == icp_picture_pixel(x - 1, y);
        same += y && v == icp_picture_pixel(x, y - 1);
    }
    CHECK(seen_values == 1024 && !same);
    struct icp_picture p = take(Fine, 0, IcpPictureDone);
    CHECK(p.handle == 0x77 && p.commands == 0x100000 && p.scratch == 0x8000 && p.equal == all && !p.apart && !p.outside && !p.closed && p.first == ~0u && !f.open);
    CHECK(p.written == all / 4 * 5 / 4);
    p = take(NoSession, -5, IcpPictureSession);      CHECK(p.answer == 2 && !p.handle && p.closed == 1 && !f.steps);
    p = take(ConfigFails, -5, IcpPictureConfig);     CHECK(p.result == 6 && !p.closed && !f.open && f.steps == 1);
    p = take(WantsMuch, -12, IcpPictureConfig);      CHECK(p.commands == IcpOrders && !f.open && f.steps == 1);
    p = take(FrameFails, -5, IcpPictureFrame);       CHECK(p.answer == 11 && !p.written && !p.closed && !f.open);
    p = take(NoPicture, -60, IcpPictureFrame);       CHECK(!p.written && p.closed == 1 && p.waited >= 3000 && f.open);
    p = take(PictureBites, -5, IcpPictureFrame);     CHECK(p.closed == 1 && f.dog[1] == 2);
    p = take(OnePixel, -74, IcpPictureCompare);      CHECK(p.equal == all - 1 && p.first == (7 << 16 | 4) && p.apart == 16 && !p.closed);
    p = take(OneLess, -74, IcpPictureCompare);       CHECK(p.first == 239 << 16 && p.equal < all);
    p = take(Overruns, -74, IcpPictureCompare);      CHECK(p.equal == all && p.outside == 1);
    p = take(WrongAnswer, -71, IcpPictureFrame);     CHECK(p.equal == all && !p.closed);
    p = take(StaysOpen, 0, IcpPictureClose);         CHECK(p.closed == -5 && p.equal == all);

    const uint32_t big = 4096 * 3072;
    for (uint32_t y = 0; y < 3072; y += 7) for (uint32_t x = 316; x < 4096; ++x) {      /* a strip in another's place would be seen */
        CHECK(icp_picture_pixel(x, y) != icp_picture_pixel(x - 1, y));
        same += icp_picture_pixel(x, y) == icp_picture_pixel(x - 316, y);
    }
    CHECK(same < big / 7 / 50);
    p = take_of(&icp_full, Fine, 0, IcpPictureDone);
    CHECK(p.equal == big && !p.apart && !p.outside && !p.closed && p.written == big / 4 * 5 / 4 && !f.open);
    p = take_of(&icp_full, LostStrip, -74, IcpPictureCompare);     CHECK(p.equal < big - 300 * 3072 && p.equal > big - 330 * 3072 && (p.first & 0xffff) == 3476);
    p = take_of(&icp_full, OnePixel, -74, IcpPictureCompare);      CHECK(p.equal == big - 1 && p.first == (7 << 16 | 4));
    p = take_of(&icp_full, Overruns, -74, IcpPictureCompare);      CHECK(p.equal == big && p.outside == 1);
    /* One session after another in one run of the firmware, as on the phone. */
    struct icp_state s = run(Good, 0);
    struct icp_picture two[2] = {{0}, {0}};
    f.width = 320; f.height = 240;
    CHECK(!icp_picture(&io, &s, f.orders, f.pixels, &icp_small, &two[0]) && two[0].equal == all);
    f.width = 4096; f.height = 3072; f.steps = 0;
    CHECK(!icp_picture(&io, &s, f.orders, f.pixels, &icp_full, &two[1]) && two[1].equal == big);
    const struct icp_shape bad[] = {{0, 240}, {330, 240}, {5120, 1000}, {4096, 3073}};
    for (unsigned i = 0; i < 4; ++i) CHECK(icp_picture(&io, &s, f.orders, f.pixels, &bad[i], &p) == -22);
}
static void rings(void)      /* any sizes, many times around the ring */
{
    uint32_t packet[64], got[64];
    memset(&f, 0, sizeof f);
    icp_prepare(&io);
    f.gp[6] = ICP_UNCACHED + IcpAtTable;
    srand(1);
    for (unsigned n = 0; n < 5000; ++n) {
        const uint32_t words = 2 + (uint32_t)rand() % 62;
        for (uint32_t i = 0; i < words; ++i) packet[i] = (uint32_t)rand();
        packet[0] = words * 4;
        put(1 + n % 2, packet, words);
        CHECK(icp_receive(&io, 1 + n % 2, got, 64) == (int)words && !memcmp(packet, got, words * 4));
        CHECK(!icp_receive(&io, 1 + n % 2, got, 64));
    }
    packet[0] = 64 * 4;                                          /* longer than the reader's space: cut, and the next one is found */
    put(1, packet, 64);
    const uint32_t next[2] = {8, 77};
    put(1, next, 2);
    CHECK(icp_receive(&io, 1, got, 4) == 4 && icp_receive(&io, 1, got, 4) == 2 && got[1] == 77);
}
static void quiet_write(void *c, uint32_t region, uint32_t at, uint32_t value) {(void)c; CHECK(region == IcpIrq && at == 0x124 && value == 1);}
static void full(void)       /* a ring nobody empties refuses, and overwrites nothing */
{
    struct icp_io q = io;
    q.write = quiet_write;
    memset(&f, 0, sizeof f);
    icp_prepare(&q);
    uint32_t packet[16] = {64, 5}, sent = 0;
    while (!icp_send(&q, packet)) CHECK(++sent < 1000);
    CHECK(sent == 127 && icp_send(&q, packet) == -55);
    for (uint32_t at = 0; at < IcpPage / 4; ++at) CHECK(!f.memory[(IcpAtCommand + IcpCommandWords * 4) / 4 + at]);
}
/* The gate: opens by itself, when asked, or not at all. */
static uint32_t top[8], how;
static void gate_nap(void *c, unsigned ms)
{
    (void)c; (void)ms;
    if (how == 0 || (how == 1 && top[5])) top[6] = 1;
    if (how == 3 && !top[5]) top[6] = 0;
}
static void gate(void)
{
    uint32_t status;
    how = 0; memset(top, 0, sizeof top); CHECK(!icp_gate(top, true, gate_nap, &status) && !top[5] && status == 0x10000);
    how = 1; memset(top, 0, sizeof top); CHECK(!icp_gate(top, true, gate_nap, &status) && top[5] == 1 && status == 0x10000);
    how = 2; memset(top, 0, sizeof top); CHECK(icp_gate(top, true, gate_nap, &status) == -60 && status == 0);
    how = 3; top[5] = top[6] = 1;        CHECK(!icp_gate(top, false, gate_nap, &status) && !top[5] && status == 1);
    how = 2; top[5] = 1; top[6] = 3;     CHECK(icp_gate(top, false, gate_nap, &status) == -60 && status == 0x30003);
}
int main(void)
{
    struct icp_state s = run(Good, 0);
    CHECK(s.step == IcpStepAnswered && s.version == 0x12345678 && s.interface_version == 0x02000001 && s.device == 0x680 && s.processors == 1 && s.hardware[0] == 0x20000000);
    CHECK(f.lines == 1 && !strcmp(f.line, "hello from the stand-in") && s.messages == 2 && s.irq == IcpIrqMessage && !f.mask && !s.crash[0]);
    s = run(Silent, -60);     CHECK(s.step == IcpStepReady && s.waited == 1500 && s.gp[2] == 1);
    s = run(Refuses, -5);     CHECK(s.step == IcpStepReady && s.ready == 2);
    s = run(InitFails, -5);   CHECK(s.step == IcpStepInit && s.result == 1);
    s = run(NoInit, -60);     CHECK(s.step == IcpStepInit && f.slept >= 5000);
    s = run(WrongPing, -71);  CHECK(s.step == IcpStepPing);
    s = run(BadSize, -71);    CHECK(s.step == IcpStepInit);
    s = run(BadIndex, -22);   CHECK(s.step == IcpStepInit);
    s = run(Bites, -5);       CHECK(!strcmp(s.crash, "assert in icp.c ") && f.dog[0] == 1 && f.dog[1] == 2);
    s = run(Stray, 0);        CHECK(s.odd == 0x20008 && s.messages == 3);
    s = run(LongLog, 0);      CHECK(f.lines == 101 && s.logs == 101 && strlen(f.line) == 159);
    pictures();
    rings();
    full();
    gate();
    printf("icp: %u checks, 0 failures\n", checks);
    return 0;
}
