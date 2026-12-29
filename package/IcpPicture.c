/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See IcpPicture.h. */
#include "IcpPicture.h"
#include <string.h>

enum {Width = IcpPictureWidth, Height = IcpPictureHeight, Stride = IcpPictureStride, Raw10 = 2 /* MIPI: four pixels in five bytes */};

static void word(volatile uint32_t *memory, uint32_t at, uint32_t value) {memory[at / 4] = value;}
static void half(volatile uint32_t *memory, uint32_t at, uint32_t value)
{
    const unsigned shift = 8 * (at & 2);
    memory[at / 4] = (memory[at / 4] & ~(0xffffu << shift)) | value << shift;
}
/* Every value from 0 to 1023, no two rows or colours alike, and far from flat: a pixel that moves or is smoothed is found. */
uint32_t icp_picture_pixel(uint32_t x, uint32_t y) {return (x * 37 + y * 101 + (x / 32 + y / 32) * 300) & 1023;}
static void row_of(uint32_t y, uint8_t *to)
{
    for (uint32_t x = 0; x < Width; x += 4, to += 5) {
        to[4] = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t v = icp_picture_pixel(x + i, y);
            to[i] = (uint8_t)(v >> 2);
            to[4] = (uint8_t)(to[4] | (v & 3) << 2 * i);
        }
    }
}
static uint32_t pixel_in(const uint8_t *row, uint32_t x)
{
    row += x / 4 * 5;
    return (uint32_t)row[x & 3] << 2 | (row[4] >> 2 * (x & 3) & 3);
}

/* What the picture is, in and out: of twelve images of 0x60 bytes the first two. */
static void config(volatile uint32_t *orders)
{
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t at = IcpAtConfig + i * 0x60;
        word(orders, at, Raw10);
        word(orders, at + 4, Width);
        word(orders, at + 8, Height);
        word(orders, at + 0x40, Stride);
        word(orders, at + 0x44, Height);
    }
}
/* The strips: a head with one pass, then what the only strip covers. All ranges are first and last. */
static void strips(volatile uint32_t *orders)
{
    const uint32_t head = IcpAtStrips, pass = head + 8, strip = head + IcpStripsHead, pixels = Width * Height;
    word(orders, head, 1 | 2 << 16);                             /* strips used, and room for */
    word(orders, head + 4, 1);                                   /* passes */
    half(orders, pass + 2, Height - 1);                          /* the lines read */
    half(orders, pass + 4 * 2 + 2, Height - 1);                  /* and written: the full picture */
    half(orders, pass + 4 * 3 + 2, 0xffff);                      /* statistics: none, as the maker's library says it */
    half(orders, pass + 4 * 4 + 2, 1);
    word(orders, pass + 0x2c + 4 * 12, 1);                       /* the cut before the full picture is written: all of it */
    half(orders, pass + 0x2c + 4 * 12 + 6, Height - 1);
    half(orders, pass + 0x190, 1);                               /* strips in this pass, and where: from the pass on */
    word(orders, pass + 0x194, IcpStripsHead - 8);
    word(orders, head + 0x1160, pixels);                         /* sums: read, written, and all */
    word(orders, head + 0x1188 + 4, pixels);
    word(orders, head + 0x1278, pixels);
    word(orders, head + 0x127c, 1);                              /* new */
    half(orders, strip + 2, Width - 1);
    half(orders, strip + 4 * 2 + 2, Width - 1);
    half(orders, strip + 0x1c, 1 | 1 << 8);                      /* the first one and the last one */
    word(orders, strip + 0x2c + 4 * 12, 1);
    half(orders, strip + 0x2c + 4 * 12 + 6, Width - 1);
    word(orders, strip + 0x1dc, 1);
    word(orders, strip + 0x1e0, 1);
    word(orders, strip + 0x2e8, pixels);
}
static void frame(volatile uint32_t *orders)
{
    const uint32_t set = IcpAtFrame + 0x34, out = set + 0x14;    /* twelve images of 0x14 bytes, in the order of config() */
    word(orders, IcpAtFrame, 1);                                 /* cores */
    word(orders, IcpAtFrame + 4, 33333333);                      /* ns it may take */
    word(orders, IcpAtFrame + 0x10, ICP_ORDERS + IcpAtCommands);
    word(orders, IcpAtFrame + 0x18, ICP_ORDERS + IcpAtSettings);
    word(orders, IcpAtFrame + 0x1c, ICP_ORDERS + IcpAtStrips);
    word(orders, IcpAtFrame + 0x20, ICP_ORDERS + IcpAtPrograms); /* a list with nothing in it: no correction needs numbers */
    word(orders, IcpAtFrame + 0x24, 1);                          /* the picture's number */
    word(orders, IcpAtFrame + 0x30, 1);                          /* pictures in this order */
    word(orders, set, ICP_PIXELS + IcpAtInput);
    word(orders, out, ICP_PIXELS + IcpAtOutput);
}
void icp_picture_prepare(volatile uint32_t *orders, volatile uint32_t *pixels)
{
    config(orders);
    frame(orders);
    strips(orders);
    /* All corrections are off (zero). The limits of the full picture: none, for brightness and colour. */
    word(orders, IcpAtSettings + 0x30c, 0x3fff);
    word(orders, IcpAtSettings + 0x314, 0x3fff);
    word(orders, IcpAtSettings + 0x3cc, 0x3f800000);             /* the smallest scale: 1.0 */
    for (uint32_t y = 0; y < Height; ++y) {
        uint32_t row[Stride / 4];
        row_of(y, (uint8_t *)row);
        for (uint32_t i = 0; i < Stride / 4; ++i) word(pixels, IcpAtInput + y * Stride + 4 * i, row[i]);
    }
    for (uint32_t at = 0; at < IcpOutputRoom; at += 4) word(pixels, IcpAtOutput + at, IcpUntouched);
}
static void compare(volatile uint32_t *pixels, struct icp_picture *p)
{
    p->first = ~0u;
    for (uint32_t y = 0; y < Height; ++y) {
        uint32_t got[Stride / 4], want[Stride / 4], untouched[Stride / 4];
        for (uint32_t i = 0; i < Stride / 4; ++i) {
            got[i] = pixels[(IcpAtOutput + y * Stride) / 4 + i];
            untouched[i] = IcpUntouched;
        }
        row_of(y, (uint8_t *)want);
        for (uint32_t x = 0; x < Width; ++x) {
            const uint32_t is = pixel_in((uint8_t *)got, x), should = pixel_in((uint8_t *)want, x), apart = is > should ? is - should : should - is;
            p->written += is != pixel_in((uint8_t *)untouched, x);
            p->equal += !apart;
            if (apart > p->apart) p->apart = apart;
            if (apart && p->first == ~0u) {
                p->first = y << 16 | x;
                p->got = is;
                p->want = should;
            }
        }
    }
    for (uint32_t at = IcpPictureSize; at < IcpOutputRoom; at += 4) p->outside += pixels[(IcpAtOutput + at) / 4] != IcpUntouched;
}

/* One order for the session, and the answer to it. Its words from the result on go to what. */
static int order(const struct icp_io *io, struct icp_state *s, struct icp_picture *p, uint32_t opcode, uint32_t address, uint32_t *what, unsigned ms)
{
    const bool direct = opcode == IcpBpsDestroy;
    uint32_t packet[64] = {direct ? 0x2c : 0x28, direct ? IcpCmdDirect : IcpCmdIndirect, opcode, opcode, 0, 0, 0, 1, p->handle, address, 0};
    int rc = icp_send(io, packet);
    if (rc || (rc = icp_await(io, s, direct ? IcpMsgDirect : IcpMsgIndirect, packet, 64, ms)) < 0) return rc;
    if (rc < 9 || packet[2] != opcode || packet[3] != opcode) return -71;
    p->answer = packet[7];
    p->result = packet[8];
    if (what) {
        what[0] = rc > 9 ? packet[9] : 0;
        what[1] = rc > 10 ? packet[10] : 0;
    }
    return p->answer || p->result ? -5 : 0;
}
static int step(const struct icp_io *io, struct icp_picture *p, int number, const char *name)
{
    p->step = number;
    io->say(io->context, name);
    return number;
}
static int process(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, volatile uint32_t *pixels, struct icp_picture *p)
{
    uint32_t packet[64] = {0x1c, IcpCmdCreate, IcpBpsStream, 1}, wants[2];
    int rc;
    step(io, p, IcpPictureSession, "a session for the picture");
    if ((rc = icp_send(io, packet)) || (rc = icp_await(io, s, IcpMsgCreated, packet, 64, 5000)) < 0) return rc;
    if (rc < 4) return -71;
    p->answer = packet[2];
    p->handle = packet[2] ? 0 : packet[3];
    if (!p->handle) return -5;

    step(io, p, IcpPictureConfig, "what the picture is");
    if ((rc = order(io, s, p, IcpBpsConfig, ICP_ORDERS + IcpAtConfig, wants, 5000))) return rc;
    p->commands = wants[0];
    p->scratch = wants[1];
    if (p->commands > IcpCommandsSize || p->scratch > IcpScratchSize) return -12;
    word(orders, IcpAtFrame + 0x14, p->commands);
    if (p->scratch) word(orders, IcpAtFrame + 0x34 + 11 * 0x14, ICP_PIXELS + IcpAtScratch);

    step(io, p, IcpPictureFrame, "the picture");
    const uint32_t before = s->slept;
    rc = order(io, s, p, IcpBpsFrame, ICP_ORDERS + IcpAtFrame, NULL, 3000);
    p->waited = s->slept - before;
    compare(pixels, p);                                          /* also after an error: how far did it get */
    if (rc) return rc;
    step(io, p, IcpPictureCompare, "is it right");
    return p->equal == Width * Height && !p->outside ? 0 : -74;
}
int icp_picture(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, volatile uint32_t *pixels, struct icp_picture *p)
{
    icp_picture_prepare(orders, pixels);
    p->closed = 1;
    io->write(io->context, IcpIrq, IcpIrqMask, IcpIrqMessage | IcpIrqBite);
    p->error = process(io, s, orders, pixels, p);
    if (p->error) {
        const int32_t hello = s->error;
        icp_fail(io, s, p->error);
        s->error = hello;                                        /* it did say hello */
    }
    /* A firmware that does not answer any more is not asked again: it is stopped next. */
    if (p->handle && p->error != -60 && s->bites == 0) {
        const int32_t reached = p->step;
        const uint32_t answer = p->answer, result = p->result;
        step(io, p, IcpPictureClose, "the session ends");
        p->closed = order(io, s, p, IcpBpsDestroy, 0, NULL, 2000);
        if (p->error) {
            p->step = reached;
            p->answer = answer;
            p->result = result;
        }
    }
    io->write(io->context, IcpIrq, IcpIrqMask, 0);
    if (!p->error && !p->closed) p->step = IcpPictureDone;
    return p->error;
}
