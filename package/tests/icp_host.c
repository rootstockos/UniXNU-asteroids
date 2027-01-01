/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* IcpWire.c, IcpPicture.c and IcpColour.c against a stand-in for the image processor's firmware, which finds everything as the real one has to: through the addresses in the
 * registers. */
#include "icp_look.h"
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
    uint32_t orders[IcpOrders / 4], pixels[IcpPixels / 4], open, wants, steps, width, height, registers[0x3000];
    const struct icp_colour *colour;                             /* set: a session with IPE is expected */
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
/* Programs of register writes, run word by word; tables, which come after the commands, are in one of their own kind. */
static void run_programs(const uint32_t *list, uint32_t kind, uint32_t where, uint32_t most)
{
    for (uint32_t i = 0; i < list[1]; ++i) {
        const uint32_t *entry = list + 2 + 6 * i, size = (entry[1] >> 12) + 1, *command = reach(entry[0], size), *end = command + size / 4;
        const bool tables = entry[2] == kind;
        CHECK((tables || (!i && entry[2] == IcpProgramGeneric)) && !(entry[1] & 0xfff) && !(size & 3) && !entry[3] && !entry[4] && !entry[5]);
        while (command < end) {
            const uint32_t count = command[0] & 0xffff, at = command[1];
            if (tables) {
                const uint32_t *table = reach(at, count + 1);
                CHECK(command[0] >> 16 == 0x121 && (count + 1) % 4 == 0 && command[2] >> 24 && (command[2] & 0xffffff) == where && table >= end);
                command += 3;
                continue;
            }
            CHECK(command[0] >> 24 == 3 && count && at + 4 * count <= most && !(at & 3) && command + 2 + count <= end);
            memcpy(&f.registers[at / 4], command + 2, 4 * count);
            command += 2 + count;
        }
    }
}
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
/* IPE: every strip as its numbers say. The patches are flat, so a pixel's colours are those of the four around the place it is taken from. */
static uint32_t row_bytes(const struct icp_colour *c)
{
    return c->in_stride ? c->in_stride : c->format == 3 ? c->width * 3 / 2 : c->format == 4 ? c->width * 7 / 4 : c->format ? c->width * 2 : c->width * 5 / 4;
}
static uint32_t raw_at(const uint8_t *from, uint32_t x, uint32_t y)
{
    const uint8_t *row = from + y * row_bytes(f.colour), *four = row + x / 4 * 5, *two = row + x / 2 * 3, *seven = row + x / 4 * 7;
    switch (f.colour->format) {
    case 0: return (uint32_t)four[x & 3] << 2 | (four[4] >> 2 * (x & 3) & 3);
    case 3: return (uint32_t)two[x & 1] << 2 | (two[2] >> (4 * (x & 1) + 2) & 3);
    case 4: return (uint32_t)seven[x & 3] << 2 | (((uint32_t)seven[4] | (uint32_t)seven[5] << 8 | (uint32_t)seven[6] << 16) >> (6 * (x & 3) + 4) & 3);
    default: return ((uint32_t)row[2 * x] | (uint32_t)row[2 * x + 1] << 8) >> (f.colour->format == IcpBayer12 ? 2 : 4);
    }
}
static void scale_check(const uint32_t *at, uint32_t in, uint32_t out)
{
    const uint32_t first = half_at(at, 4), last = half_at(at, 6);
    CHECK(at[0] == 1 && last < in && first <= last && half_at(at, 0x16) == last - first + 1 && half_at(at, 0x18) == out && half_at(at, 0x1c) == 3 && at[3] < 1 << 21);
    /* The last pixel lies inside. */
    CHECK((at[3] + (uint64_t)(out - 1) * at[4]) >> 21 <= last - first);
}
/* The step that makes it larger: where in its input, from the strip's or the picture's first pixel, output n's middle is, in 1/2^21. */
static int64_t enlarged_place(const uint32_t *at, const uint32_t *cut, uint32_t in, uint32_t taps, uint32_t from, uint32_t n)
{
    const uint32_t first = half_at(at, 0x28), last = half_at(at, 0x2a), out = half_at(at, 2);
    const int64_t begin = ((int64_t)half_at(at, 4) - taps / 2 - 1) * (1 << 21) + at[6];
    CHECK(at[9] == 1 && at[12] == 1 && at[13] == at[10] && cut[0] == 1 && cut[1] == at[10] && first <= last && last < in && half_at(at, 0) == last - first + 1 && at[6] < 1 << 21);
    CHECK(half_at(at, 4) <= taps && half_at(at, 4) >= taps / 2 - 1 && out >= from && out <= 4096 && n < out && at[7] <= 1 << 21 && at[7] >= (1 << 21) / IcpColourLargest - 1);
    return begin + (int64_t)n * at[7] + ((int64_t)first << 21);
}
static uint8_t made(const uint32_t *row, const uint32_t *rgb)
{
    int32_t v = 0;
    const uint32_t coefficient[3] = {row[0] & 0x1fff, row[0] >> 16 & 0x1fff, row[1] & 0x1fff};
    for (unsigned i = 0; i < 3; ++i) v += ((int32_t)(coefficient[i] << 19) >> 19) * (int32_t)rgb[(i + 1) % 3];      /* green, blue, red */
    v = (v >> 10) + ((int32_t)row[2] >> 21);
    const int32_t most = (int32_t)(row[5] >> 22);
    return (uint8_t)((v < 0 ? 0 : v > most ? most : v) >> 2);
}
static void colour_picture(const uint32_t *order)
{
    const struct icp_colour *c = f.colour;
    const uint32_t *frame = reach(order[9], IcpColourFrameSize), *strips = reach(frame[0], IcpColourStripsHead), *settings = reach(frame[1], IcpColourSettingsSize);
    const uint32_t *none = reach(frame[8], 8), *list = reach(frame[8] + frame[0xa4 / 4], 20);
    CHECK(frame[0xa4 / 4] && !none[1] && frame[6] == 1 && frame[5] == f.wants && frame[0xb4 / 4] == 1 && frame[0xb8 / 4] == 1);
    reach(frame[4], frame[5]);
    CHECK(settings[0xe2c / 4] == 255 && settings[0xe34 / 4] == 255 && settings[0x12c0 / 4] == 0x3f800000);
    CHECK(list[1] == 1 || list[1] == 2);
    run_programs(list, IcpProgramCurve, 0x4c08, 0xc000);
    const uint32_t *set = frame + 0xbc / 4;
    for (unsigned i = 0; i < 350; ++i) CHECK(!set[i] || i == 0 || i == 40 || i == 41 || i == 80);
    uint8_t *scratch = (uint8_t *)reach(set[80], c->width * c->height + 0x15c0);
    const uint32_t raw = row_bytes(c);
    const uint8_t *from = (uint8_t *)reach(set[0], raw * c->height);
    uint8_t *y_to = (uint8_t *)reach(set[40], c->stride * c->out_height), *uv_to = (uint8_t *)reach(set[41], c->stride * c->out_height / 2);
    memset(scratch, 0x77, c->width * c->height + 0x15c0);         /* hurts whatever else lies there */
    CHECK(from + raw * c->height <= y_to && y_to + c->stride * c->out_height <= uv_to);
    const uint32_t *pass = strips + 0x44 / 4, count = half_at(strips, 0x38), *strip = pass + pass[0x584 / 4] / 4;
    CHECK(strips[0] == 1 && strips[0x40 / 4] == 1 && count && count <= half_at(strips, 0x3a) && half_at(pass, 0x580) == count && strip == strips + IcpColourStripsHead / 4);
    reach(frame[0], IcpColourStripsHead + half_at(strips, 0x3a) * IcpColourStripSize);
    CHECK(frame[0] + IcpColourStripsHead + half_at(strips, 0x3a) * IcpColourStripSize <= frame[8]);
    const uint32_t *down = pass + (0x3fc + 3 * 0x30) / 4, *down2 = down + 12;
    const uint32_t *zoom = strips + 0x2fc0 / 4;
    const bool more = half_at(pass, 0);
    CHECK(more == (half_at(pass, 0x20) == 1) && more == (zoom[0x24c / 4] == 1) && !(more && zoom[0x280 / 4]));
    scale_check(down, more ? c->out_height : c->height, c->out_height);
    scale_check(down2, more ? c->out_height : c->height, c->out_height / 2);
    if (more) CHECK(down[4] == 1 << 21 && down2[4] == 2 << 21 && half_at(pass, 2) % 2 == 0);
    uint32_t edge = c->out_width;
    for (uint32_t i = 0; i < count; ++i, strip += IcpColourStripSize / 4) {
        const uint32_t left = half_at(strip, 0), right = half_at(strip, 2) + 1, first = half_at(strip, 80), last = half_at(strip, 82) + 1, out = last - first;
        const uint32_t *up = strip + 0xe8 / 4, *across = strip + (0x648 + 3 * 0x30) / 4, *across2 = across + 12;
        CHECK(last == edge && first < last && !(first & 1) && left < right && right - left <= IcpStripWidth && !(left & 3) && !(right & 3));
        const uint32_t *cut = strip + 0x5a0 / 4, before = half_at(cut, 4), scaled = half_at(across, 0x18);
        CHECK(half_at(strip, 0xa8) == 0x101 && (c->window.width || ((first == 0) == (left == 0) && (last == c->out_width) == (right == c->width))) && right <= c->width);
        CHECK(cut[0] == 1 && cut[3] == 1 && half_at(cut, 6) + 1u - before == out && half_at(cut, 6) < scaled && half_at(cut, 16) == before / 2 && half_at(cut, 18) + 1u - before / 2 == out / 2);
        const uint32_t inside = left + half_at(up, 0x10), wide = half_at(up, 0x12) - half_at(up, 0x10) + 1;
        CHECK(inside == left && inside + wide == right && (more || (half_at(across, 4) >= (left ? IcpColourOverlap : 0) && half_at(across, 6) + (right < c->width ? IcpColourOverlap : 0) < wide)));
        scale_check(across, more ? out : wide, scaled);
        scale_check(across2, more ? out : wide, scaled / 2);
        const uint32_t *lift = strip + 0xac / 4, *lift_cut = strip + 0x5dc / 4;
        if (more) {
            /* Six pixels around each, and enough beside them for the colours; or the picture's edge. */
            const int64_t begin = enlarged_place(lift, lift_cut, wide, 6, out, 0), end = enlarged_place(lift, lift_cut, wide, 6, out, out - 1);
            CHECK(half_at(lift, 0x28) >= (left ? IcpColourOverlap : 0) && half_at(lift, 0x2a) + (right < c->width ? IcpColourOverlap : 0) < wide && half_at(lift, 2) <= IcpStripWidth);
            CHECK(((begin >> 21) - 2 >= half_at(lift, 0x28) || (!left && !half_at(lift, 0x28))) && ((end >> 21) + 3 <= half_at(lift, 0x2a) || (right == c->width && half_at(lift, 0x2a) == wide - 1)));
            CHECK(across[4] == 1 << 21 && across2[4] == 2 << 21 && !before);
        }
        for (uint32_t y = 0; y < c->out_height; ++y) for (uint32_t x = 0; x < out; ++x) {
            const uint64_t at = across[3] + (uint64_t)(before + x) * across[4], row = down[3] + (uint64_t)y * down[4];
            const uint32_t sx = inside + half_at(across, 4) + (uint32_t)(at >> 21), sy = half_at(down, 4) + (uint32_t)(row >> 21), ex = sx & ~1u, ey = sy & ~1u, ox = c->order == 1 || c->order == 2, oy = c->order >> 1;
            /* Seen from the whole picture, output pixel n comes from n * step. */
            if (more) {
                const int64_t px = enlarged_place(lift, lift_cut, wide, 6, out, before + x) + ((int64_t)inside << 21), py = enlarged_place(pass, pass + (0x2f4 + 13 * 12) / 4, c->height, 4, c->out_height, y);
                const double wx = (c->window.width ? c->window.x / 256. : 0) + (first + x + .5) * (c->window.width ? c->window.width / 256. : c->width) / c->out_width - .5,
                             wy = (c->window.width ? c->window.y / 256. : 0) + (y + .5) * (c->window.width ? c->window.height / 256. : c->height) / c->out_height - .5;
                const double ax = px / 2097152. - wx, ay = py / 2097152. - wy;
                CHECK(ax < .01 && ax > -.01 && ay < .01 && ay > -.01);
                const int64_t nx = (px + (1 << 20)) >> 21, ny = (py + (1 << 20)) >> 21;
                const uint32_t mx = nx < 0 ? 0 : nx >= c->width ? c->width - 1 : (uint32_t)nx, my = ny < 0 ? 0 : ny >= c->height ? c->height - 1 : (uint32_t)ny;
                const uint32_t qx = mx & ~1u, qy = my & ~1u;
                const uint32_t rgb[3] = {raw_at(from, qx + ox, qy + oy), raw_at(from, qx + 1 - ox, qy + oy), raw_at(from, qx + 1 - ox, qy + 1 - oy)}, *m = &f.registers[0x4e68 / 4];
                y_to[y * c->stride + first + x] = made(m, rgb);
                if ((x | y) & 1) continue;
                uv_to[y / 2 * c->stride + first + x] = made(m + 6, rgb);
                uv_to[y / 2 * c->stride + first + x + 1] = made(m + 12, rgb);
                continue;
            }
            if (!y) CHECK(sx == (uint32_t)((((uint64_t)c->window.x << 13) + (uint64_t)(first + x) * across[4]) >> 21) && sx < right);
            const uint32_t rgb[3] = {raw_at(from, ex + ox, ey + oy), raw_at(from, ex + 1 - ox, ey + oy), raw_at(from, ex + 1 - ox, ey + 1 - oy)}, *m = &f.registers[0x4e68 / 4];
            y_to[y * c->stride + first + x] = made(m, rgb);
            if ((x | y) & 1) continue;
            uv_to[y / 2 * c->stride + first + x] = made(m + 6, rgb);
            uv_to[y / 2 * c->stride + first + x + 1] = made(m + 12, rgb);
        }
        edge = first;
    }
    CHECK(!edge);
}
static void session(uint32_t *p)
{
    const uint32_t base = f.colour ? 4 : 0;                      /* IPE's orders are numbered four higher */
    if (p[1] == IcpCmdCreate) {
        CHECK(p[0] == 0x1c && p[2] == (f.colour ? IcpColourStream : IcpBpsStream) && !f.open);
        const uint32_t ack[8] = {32, IcpMsgCreated, f.fault == NoSession ? 2 : 0, 0x77, p[3], p[4], p[5], p[6]};
        f.open = f.fault != NoSession;
        put(1, ack, 8);
        return;
    }
    CHECK(f.open && p[7] == 1 && p[8] == 0x77 && p[2] == p[3]);
    uint32_t ack[12] = {0x30, p[1] == IcpCmdDirect ? IcpMsgDirect : IcpMsgIndirect, p[2], p[3], p[4], p[5], p[6]};
    if (f.colour && p[2] == IcpColourConfig) {
        const uint32_t *c = reach(p[9], IcpColourConfigSize), *out = c + 8 * 24;
        CHECK(p[0] == 0x28 && f.steps++ == 0 && c[0] == (f.colour->format ? f.colour->format : 2) && c[1] == f.colour->width && c[2] == f.colour->height && c[3] == f.colour->order && c[16] == row_bytes(f.colour) && c[17] == c[2]);
        CHECK(out[0] == 0x14 && out[1] == f.colour->out_width && out[2] == f.colour->out_height && out[16] == f.colour->stride && out[17] == out[2] && out[18] == out[16] &&
              out[19] == out[2] / 2);
        for (unsigned i = 1; i < 70; ++i) CHECK(i == 8 || !c[i * 24]);
        f.wants = 0x100000;
        ack[9] = f.colour->width * f.colour->height + 0x15c0;     /* the other way round than BPS */
        ack[10] = f.wants;
    } else if (p[2] == IcpBpsConfig) {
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
    } else if (p[2] == IcpBpsFrame + base) {
        CHECK(p[0] == 0x28 && p[1] == IcpCmdIndirect && f.steps++ == 1);
        if (f.fault == NoPicture) return;
        if (f.fault == PictureBites) {f.pending |= IcpIrqBite; return;}
        if (f.fault == FrameFails) ack[7] = 11;
        else if (f.colour) colour_picture(p);
        else picture(p);
        if (f.fault == WrongAnswer) ack[3] ^= 1;
    } else {
        CHECK(p[2] == IcpBpsDestroy + base && p[0] == 0x2c && p[1] == IcpCmdDirect);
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
/* As iOS wants its previews: 12 million pixels, which need more room than the tests' other pictures. */
#define PREVIEW .format = IcpBayer12, .out_width = 4032, .out_height = 3024, .stride = 4032, .out_at = 0x600000, .room = IcpPixels
#define MAIN_SIZE .width = 2040, .height = 1536, .in_stride = 4080
#define TELE_SIZE .width = 2048, .height = 1536
#define PART(x, y, w) .window = {(uint32_t)((x) * 256), (uint32_t)((y) * 256), (uint32_t)((w) * 256), (uint32_t)((w) * 192)}
static const struct {struct icp_colour shape; enum paint what;} views[] = {
    {{.width = 320, .height = 240, .out_width = 320, .out_height = 240, .stride = 320}, Patches},
    {{MAIN_SIZE, PREVIEW, PART(0, 3, 2040)}, Patches}, {{TELE_SIZE, PREVIEW, PART(16, 12, 2016)}, Waves}, {{MAIN_SIZE, PREVIEW, PART(0, 3, 2040)}, Bars},
    {{MAIN_SIZE, PREVIEW, PART(300.1, 200.7, 1500.4)}, Bars}, {{TELE_SIZE, PREVIEW, PART(520, 390, 1008)}, Bars},
    {{MAIN_SIZE, .format = IcpBayer12, .out_width = 2560, .out_height = 1920, .stride = 2560, .out_at = 0x600000, .room = IcpPixels}, Bars},
    {{MAIN_SIZE, .format = IcpBayer12, .out_width = 1440, .out_height = 1080, .stride = 1472}, Bars}};
static void colours(void)
{
    static struct patches t;
    const uint8_t black[3] = {0, 128, 128}, grey[3] = {128, 128, 128}, first[6][3] = {{0, 128, 128}, {32, 128, 128}, {128, 128, 128}, {250, 128, 128}, {77, 98, 215}, {127, 70, 54}};
    uint8_t yuv[3];
    colour_want(&icp_full_range, 0, yuv);  CHECK(!memcmp(yuv, black, 3));
    colour_want(&icp_full_range, 2, yuv);  CHECK(!memcmp(yuv, grey, 3));      /* no colour comes out of none */
    for (uint32_t i = 0; i < sizeof views / sizeof *views; ++i) {
        const struct icp_colour *c = &views[i].shape;
        struct icp_state s = run(Good, 0);
        struct icp_picture p = {0};
        f.colour = c;
        CHECK(!colour_once(&io, &s, f.orders, f.pixels, c, views[i].what, &p) && p.step == IcpPictureDone && !p.outside && p.written && !f.open);
        if (views[i].what == Bars) {                             /* none, and one that is put there is found */
            struct holes h;
            colour_holes(f.pixels, c, &h);
            CHECK(!h.count[0] && !h.count[1] && !h.count[2]);
            uint8_t *row = (uint8_t *)f.pixels + icp_colour_from(c) + 99 * c->stride;
            uint32_t white = 30;
            while (row[white] < 210 || row[white - 12] < 210 || row[white + 12] < 210) ++white;
            row[white] = 0;
            colour_holes(f.pixels, c, &h);
            CHECK(h.count[0] && h.y == 99);
            continue;
        }
        if (views[i].what == Waves) {
            struct waves w;
            colour_waves(f.pixels, c, &w);
            CHECK(w.compared > 500 && !w.wrong && !w.most);
            continue;
        }
        colour_look(f.pixels, c, &icp_full_range, &t);
        CHECK(!t.wrong && t.first == ~0u);
        for (unsigned n = 0; n < IcpPatches; ++n) for (unsigned k = 0; k < 3; ++k) CHECK(t.low[n][k] == t.high[n][k] || (c->window.width && t.low[n][k] > t.high[n][k]));
        if (!i) CHECK(!memcmp(t.low, first, sizeof first));
    }
    /* As for the preview: many pictures in a session, another part of the raw picture each time, and what does not fit is not sent and hurts nothing. */
    static uint32_t words[1025];
    const struct icp_setting odd = {2, 1}, far = {IcpColourSettingsSize, 1};
    const struct icp_run wrong[] = {{0x3068, 0, words, 0}, {0x3068, 1025, words, 0}, {0x3069, 1, words, 0}, {0xc000, 1, words, 0}, {0x3068, 1, words, 256}}, large[] = {{0, 1024, words, 0},
        {0, 1024, words, 1}, {0, 1024, words, 0}, {0, 1024, words, 1}, {0, 1024, words, 0}, {0, 1024, words, 0}, {0, 1024, words, 0}, {0, 1024, words, 0}, {0, 1024, words, 0}, {0, 1024, words, 0}};
    struct icp_colour live = views[3].shape;
    struct icp_state live_state = run(Good, 0);
    struct icp_picture session = {0};
    f.colour = &live;
    CHECK(!icp_colour_open(&io, &live_state, f.orders, &live, &session) && f.open);
    for (unsigned i = 0; i < 4; ++i) {
        live.window = (struct icp_window){i * 777, i * 555, (2040u << 8) - i * 9000, (1530u << 8) - i * 6750};
        CHECK(icp_colour_same(&live, &views[3].shape));
        paint(f.pixels, &live, Patches);
        for (unsigned k = 0; k < 5; ++k) {
            const struct icp_recipe r = {NULL, 0, &wrong[k], 1};
            CHECK(icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, &r, &session) == -22 && f.steps == 1 && !session.error);
        }
        const struct icp_recipe a = {&odd, 1, NULL, 0}, b = {&far, 1, NULL, 0}, c = {NULL, 0, large, 10};
        CHECK(icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, &a, &session) == -22 && icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, &b, &session) == -22 &&
              icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, &c, &session) == -22);
        /* What the driver sends with each: a matrix of its own before a curve for each colour. */
        const struct icp_setting on[2] = {{0x1780, 1}, {0x1784, 1}};
        const struct icp_run runs[4] = {{0x4a68, 10, words, 0}, {0x4c08, 256, words, 1}, {0x4c08, 256, words, 2}, {0x4c08, 256, words, 3}};
        const struct icp_recipe usual = {on, 2, runs, 4};
        for (unsigned n = 0; n < 10; ++n) words[n] = 1000 + i + n;
        CHECK(!icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, i ? &usual : NULL, &session));
        CHECK(!i || (!memcmp(&f.registers[0x4a68 / 4], words, 40) && f.orders[(IcpColourAtSettings + 0x1784) / 4] == 1));
        colour_look(f.pixels, &live, &icp_full_range, &t);
        CHECK(!t.wrong);
        f.steps = 1;                                             /* the stand-in expects one picture */
    }
    CHECK(!icp_colour_close(&io, &live_state, &live, &session) && !session.closed && !f.open && !session.handle);
    CHECK(icp_colour_next(&io, &live_state, f.orders, &live, &icp_full_range, NULL, &session) == -22);
    live.out_width -= 2;
    CHECK(!icp_colour_same(&live, &views[3].shape));
    /* Any size that is allowed, and none that is not. */
    srand(2);
    unsigned edges = 0;
    for (unsigned i = 0; i < 260; ++i) {
        static const uint32_t formats[] = {0, 7, 3, 4, 31};
        struct icp_state s = run(Good, 0);
        struct icp_picture p = {0};
        struct icp_colour c = {.width = 64 * (1 + (uint32_t)rand() % 20), .height = 48 + 2 * ((uint32_t)rand() % 60), .order = (uint32_t)rand() % 4, .format = formats[i % 5]};
        if (i % 3 == 0 && c.width > 64) {c.width -= 4 * (uint32_t)(rand() % 4); c.in_stride = ((c.width + 15) / 16 * 32 + 127) & ~63u;}
        if (i & 1) c.window = (struct icp_window){0, 0, (64u << 8) + (uint32_t)rand() % (((c.width - 64) << 8) + 1), (48u << 8) + (uint32_t)rand() % (((c.height - 48) << 8) + 1)};
        if (i & 1) {c.window.x = (uint32_t)rand() % ((c.width << 8) - c.window.width + 1); c.window.y = (uint32_t)rand() % ((c.height << 8) - c.window.height + 1);}
        const uint32_t w = i & 1 ? c.window.width >> 8 : c.width, h = i & 1 ? c.window.height >> 8 : c.height;
        c.out_width = (w / 4 + (uint32_t)rand() % (w * 3 / 4 + 1)) & ~1u;
        c.out_height = (h / 4 + (uint32_t)rand() % (h * 3 / 4 + 1)) & ~1u;
        if (i >= 160) {                                          /* larger */
            c.out_width = (w + (uint32_t)rand() % (3 * w)) & ~1u; c.out_height = (h + (uint32_t)rand() % (3 * h)) & ~1u;
            if (c.out_width > 4096) c.out_width = 4096;
            if (c.out_width <= w + 1) c.out_width = (w + 3) & ~1u;
            if (c.out_height <= h + 1) c.out_height = (h + 3) & ~1u;
        }
        c.stride = (c.out_width + 63) & ~63u;
        f.colour = &c;
        CHECK(!colour_once(&io, &s, f.orders, f.pixels, &c, Patches, &p) && !p.outside);
        colour_look(f.pixels, &c, &icp_full_range, &t);
        CHECK(!t.wrong);
        struct edges e;
        colour_edges(f.pixels, &c, &icp_full_range, &e);
        for (unsigned d = 0; i >= 160 && d < 2; ++d) CHECK(e.want[d] < 0 || abs(e.is[d] - e.want[d]) < 1100);         /* two pixels of the raw picture, up to four times larger */
        edges += e.want[0] >= 0;
    }
    CHECK(edges > 60);
    const struct icp_colour bad[] = {{320, 240, 321, 240, 336, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 640, 238, 640, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {330, 240, 320, 240, 320, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 320, 240, 256, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 32, 24, 64, 0, 0, 0, {0, 0, 0, 0}, 0, 0},
                                     {4096, 3074, 1440, 1080, 1472, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {4160, 240, 1440, 240, 1440, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 241, 320, 240, 320, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 320, 240, 320, 0, 4, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 1282, 960, 1344, 0, 0, 0, {0, 0, 0, 0}, 0, 0}, {320, 240, 640, 962, 640, 0, 0, 0, {0, 0, 0, 0}, 0, 0},
                                     {320, 240, 160, 120, 160, 0, 0, 0, {161 << 8, 0, 160 << 8, 120 << 8}, 0, 0}, {320, 240, 160, 120, 160, 0, 0, 0, {0, 0, 159 << 8, 121 << 8}, 0, 0},
                                     {320, 240, 160, 120, 160, 0, 0, 44, {0, 0, 0, 0}, 0, 0}, {320, 240, 160, 120, 160, 0, 0, 0, {~0u - 255, 0, 160 << 8, 120 << 8}, 0, 0}};
    struct icp_state s = run(Good, 0);
    struct icp_picture p = {0};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; ++i) CHECK(colour_once(&io, &s, f.orders, f.pixels, &bad[i], Patches, &p) == -22);
    const struct icp_colour tight = {4096, 3072, 2560, 1920, 2560, 0, 0, 0, {0, 0, 0, 0}, 0, 0};      /* no room for the scratch memory */
    f.colour = &tight;
    CHECK(colour_once(&io, &s, f.orders, f.pixels, &tight, Patches, &p) == -12 && !f.open);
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
    colours();
    rings();
    full();
    gate();
    printf("icp: %u checks, 0 failures\n", checks);
    return 0;
}
