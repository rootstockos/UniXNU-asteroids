/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See IcpPicture.h. */
#include "IcpPicture.h"
#include <string.h>

enum {Raw10 = 2 /* MIPI: four pixels in five bytes */, Piece = 64 /* pixels */, PieceWords = Piece * 5 / 4 / 4};
const struct icp_shape icp_small = {320, 240}, icp_full = {4096, 3072};

#define word icp_word
#define half icp_half
static uint32_t stride(const struct icp_shape *shape) {return shape->width * 5 / 4;}
/* Every value from 0 to 1023, no two rows or colours alike, and far from flat: a pixel that moves or is smoothed is found. */
uint32_t icp_picture_pixel(uint32_t x, uint32_t y) {return (x * 37 + y * 101 + (x / 32 + y / 32) * 300) & 1023;}
static void piece_of(uint32_t x, uint32_t y, uint32_t *words)
{
    uint8_t *to = (uint8_t *)words;
    for (uint32_t end = x + Piece; x < end; x += 4, to += 5) {
        to[4] = 0;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t v = icp_picture_pixel(x + i, y);
            to[i] = (uint8_t)(v >> 2);
            to[4] = (uint8_t)(to[4] | (v & 3) << 2 * i);
        }
    }
}
static uint32_t pixel_in(const uint32_t *words, uint32_t x)
{
    const uint8_t *piece = (const uint8_t *)words + x / 4 * 5;
    return (uint32_t)piece[x & 3] << 2 | (piece[4] >> 2 * (x & 3) & 3);
}

/* What the picture is, in and out: of twelve images of 0x60 bytes the first two. */
static void config(volatile uint32_t *orders, const struct icp_shape *shape)
{
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t at = IcpAtConfig + i * 0x60;
        word(orders, at, Raw10);
        word(orders, at + 4, shape->width);
        word(orders, at + 8, shape->height);
        word(orders, at + 0x40, stride(shape));
        word(orders, at + 0x44, shape->height);
    }
}
/* The strips: a head with one pass, then what each strip covers, the right one first. All ranges are first and last. Without corrections the
 * strips only touch. The widths are those of the maker's library, which are the same up to the rounding to whole fours. */
static void strips(volatile uint32_t *orders, const struct icp_shape *shape)
{
    const uint32_t head = IcpAtStrips, pass = head + 8, width = shape->width, lines = shape->height, pixels = width * lines;
    const uint32_t count = (width + IcpStripWidth - 1) / IcpStripWidth, wide = (width + count) / (2 * count) * 2;
    word(orders, head, count | (width / 248 + 1) << 16);         /* strips used, and the most it could be */
    word(orders, head + 4, 1);                                   /* passes */
    half(orders, pass + 2, lines - 1);                           /* the lines read */
    half(orders, pass + 4 * 2 + 2, lines - 1);                   /* and written: the full picture */
    half(orders, pass + 4 * 3 + 2, 0xffff);                      /* statistics: none, as the maker's library says it */
    half(orders, pass + 4 * 4 + 2, 1);
    word(orders, pass + 0x2c + 4 * 12, 1);                       /* the cut before the full picture is written: all of it */
    half(orders, pass + 0x2c + 4 * 12 + 6, lines - 1);
    half(orders, pass + 0x190, count);                           /* strips in this pass, and where: from the pass on */
    word(orders, pass + 0x194, IcpStripsHead - 8);
    word(orders, head + 0x1160, pixels);                         /* sums: read, written, and all */
    word(orders, head + 0x1188 + 4, pixels);
    word(orders, head + 0x1278, pixels);
    word(orders, head + 0x127c, 1);                              /* new */
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t strip = head + IcpStripsHead + (count - 1 - i) * IcpStripSize;
        const uint32_t from = (i * wide + 3) & ~3u, last = i + 1 == count, to = last ? width : ((i + 1) * wide + 3) & ~3u;
        half(orders, strip, from);
        half(orders, strip + 2, to - 1);
        half(orders, strip + 4 * 2, from);
        half(orders, strip + 4 * 2 + 2, to - 1);
        half(orders, strip + 0x1c, !i | last << 8);              /* the left one, the right one */
        word(orders, strip + 0x2c + 4 * 12, 1);
        half(orders, strip + 0x2c + 4 * 12 + 6, to - from - 1);
        word(orders, strip + 0x1dc, !i);
        word(orders, strip + 0x1e0, last);
        word(orders, strip + 0x2e8, (to - from) * lines);
    }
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
/* The registers' values as commands, which the hardware's command reader runs before each strip. */
uint32_t icp_commands(volatile uint32_t *orders, uint32_t at, uint32_t *tables, const struct icp_run *runs, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        const struct icp_run *run = &runs[i];
        if (!run->table != !tables) continue;
        if (tables) {                                            /* the commands grow from the front, the tables from the end */
            *tables -= 4 * run->count;
            for (uint32_t n = 0; n < run->count; ++n) word(orders, *tables + 4 * n, run->words[n]);
            word(orders, at, IcpWriteTable | IcpTablePorts | (4 * run->count - 1));
            word(orders, at + 4, ICP_ORDERS + *tables);
            word(orders, at + 8, run->table << 24 | run->at);
            at += 12;
            continue;
        }
        word(orders, at, IcpWriteRun | run->count);
        word(orders, at + 4, run->at);
        for (uint32_t n = 0; n < run->count; ++n) word(orders, at + 8 + 4 * n, run->words[n]);
        at += 8 + 4 * run->count;
    }
    return at;
}
void icp_program(volatile uint32_t *orders, uint32_t list, uint32_t from, uint32_t to, uint32_t kind)
{
    if (from == to) return;
    const uint32_t count = orders[(list + 4) / 4], at = list + 8 + count * 24;
    word(orders, list + 4, count + 1);
    word(orders, at, ICP_ORDERS + from);
    word(orders, at + 4, (to - from - 1) << 12);
    word(orders, at + 8, kind);
}
void icp_picture_prepare(volatile uint32_t *orders, volatile uint32_t *pixels, const struct icp_shape *shape)
{
    const uint32_t size = stride(shape) * shape->height;
    for (uint32_t at = 0; at < IcpAtCommands; at += 4) word(orders, at, 0);      /* what the picture before left */
    config(orders, shape);
    frame(orders);
    strips(orders, shape);
    /* All corrections are off (zero). The limits of the full picture: none, for brightness and colour. */
    word(orders, IcpAtSettings + 0x30c, 0x3fff);
    word(orders, IcpAtSettings + 0x314, 0x3fff);
    word(orders, IcpAtSettings + 0x3cc, 0x3f800000);             /* the smallest scale: 1.0 */
    uint32_t at = IcpAtInput;
    for (uint32_t y = 0; y < shape->height; ++y) for (uint32_t x = 0; x < shape->width; x += Piece) {
        uint32_t piece[PieceWords];
        piece_of(x, y, piece);
        for (uint32_t i = 0; i < PieceWords; ++i, at += 4) word(pixels, at, piece[i]);
    }
    for (at = 0; at < size + IcpBehind; at += 4) word(pixels, IcpAtOutput + at, IcpUntouched);
}
static void compare(volatile uint32_t *pixels, const struct icp_shape *shape, struct icp_picture *p)
{
    uint32_t at = IcpAtOutput / 4;
    p->first = ~0u;
    for (uint32_t y = 0; y < shape->height; ++y) for (uint32_t x = 0; x < shape->width; x += Piece) {
        uint32_t got[PieceWords], want[PieceWords], wrong = 0;
        piece_of(x, y, want);
        for (uint32_t i = 0; i < PieceWords; ++i) {
            got[i] = pixels[at++];
            p->written += got[i] != IcpUntouched;
            wrong |= got[i] ^ want[i];
        }
        if (!wrong) {p->equal += Piece; continue;}
        for (uint32_t i = 0; i < Piece; ++i) {
            const uint32_t is = pixel_in(got, i), should = pixel_in(want, i), apart = is > should ? is - should : should - is;
            p->equal += !apart;
            if (apart > p->apart) p->apart = apart;
            if (apart && p->first == ~0u) {
                p->first = y << 16 | (x + i);
                p->got = is;
                p->want = should;
            }
        }
    }
    for (uint32_t i = 0; i < IcpBehind / 4; ++i) p->outside += pixels[at + i] != IcpUntouched;
}

/* One order for the session, and the answer to it. Its words from the result on go to what. */
static int order(const struct icp_io *io, struct icp_state *s, struct icp_picture *p, bool direct, uint32_t opcode, uint32_t address, uint32_t *what, unsigned ms)
{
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
static void step(const struct icp_io *io, struct icp_picture *p, enum icp_picture_step to, const char *name)
{
    p->step = to;
    io->say(io->context, name);
}
int icp_open(const struct icp_io *io, struct icp_state *s, const struct icp_job *job, struct icp_picture *p)
{
    uint32_t packet[64] = {0x1c, IcpCmdCreate, job->stream, 1}, wants[2];
    int rc;
    p->closed = 1;
    io->write(io->context, IcpIrq, IcpIrqMask, IcpIrqMessage | IcpIrqBite);
    step(io, p, IcpPictureSession, "a session for the picture");
    if ((rc = icp_send(io, packet)) || (rc = icp_await(io, s, IcpMsgCreated, packet, 64, 5000)) < 0) return rc;
    if (rc < 4) return -71;
    p->answer = packet[2];
    p->handle = packet[2] ? 0 : packet[3];
    if (!p->handle) return -5;

    step(io, p, IcpPictureConfig, "what the picture is");
    if ((rc = order(io, s, p, false, job->config, ICP_ORDERS + IcpAtConfig, wants, 5000))) return rc;
    p->commands = wants[job->scratch_first];
    p->scratch = wants[!job->scratch_first];
    return p->commands > job->commands || p->scratch > job->scratch_size ? -12 : 0;
}
int icp_frame(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_job *job, struct icp_picture *p)
{
    word(orders, job->frame_at + job->size_at, p->commands);
    if (p->scratch) word(orders, job->frame_at + job->scratch_at, ICP_PIXELS + job->scratch);

    step(io, p, IcpPictureFrame, "the picture");
    const uint32_t before = s->slept;
    const int rc = order(io, s, p, false, job->frame, ICP_ORDERS + job->frame_at, NULL, 3000);
    p->waited = s->slept - before;
    return rc;
}
int icp_finish(const struct icp_io *io, struct icp_state *s, const struct icp_job *job, struct icp_picture *p)
{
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
        p->closed = order(io, s, p, true, job->destroy, 0, NULL, 2000);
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
int icp_picture(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, volatile uint32_t *pixels, const struct icp_shape *shape,
                struct icp_picture *p)
{
    static const struct icp_job job = {IcpBpsStream, IcpBpsConfig, IcpBpsFrame, IcpBpsDestroy, IcpAtFrame, 0x14, 0x34 + 11 * 0x14, IcpCommandsSize, IcpAtScratch, IcpScratchSize, false};
    if (!shape->width || shape->width % Piece || shape->width / 248 + 1 > IcpStripsMost || stride(shape) * shape->height > IcpPictureMost) return p->error = -22;
    icp_picture_prepare(orders, pixels, shape);
    if (!(p->error = icp_open(io, s, &job, p))) p->error = icp_frame(io, s, orders, &job, p);
    if (p->step == IcpPictureFrame) compare(pixels, shape, p);          /* also after an error: how far did it get */
    if (!p->error) {
        step(io, p, IcpPictureCompare, "is it right");
        if (p->equal != shape->width * shape->height || p->outside) p->error = -74;
    }
    return icp_finish(io, s, &job, p);
}
