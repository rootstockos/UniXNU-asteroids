/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See IcpColour.h. */
#include "IcpColour.h"

enum {Nv12 = 0x14, InFull = 0, OutDisplay = 8, Scratch = 16};
const struct icp_matrix icp_full_range = {{{306, 601, 117}, {-173, -339, 512}, {512, -429, -83}}, {0, 512, 512}};
/* Bytes of sixteen pixels. */
static uint32_t raw_bytes(const struct icp_colour *c) {return !c->format || c->format == IcpRaw10 ? 20 : c->format == IcpRaw12 ? 24 : c->format == IcpRaw14 ? 28 : 32;}
static uint32_t raw_stride(const struct icp_colour *c) {return c->in_stride ? c->in_stride : c->width / 16 * raw_bytes(c);}
static struct icp_window window_of(const struct icp_colour *c)
{
    return c->window.width ? c->window : (struct icp_window){0, 0, c->width << 8, c->height << 8};
}
uint32_t icp_colour_from(const struct icp_colour *c) {return c->out_at ? c->out_at : IcpAtOutput;}
uint32_t icp_colour_at(const struct icp_colour *c) {return icp_colour_from(c) + ((c->stride * c->out_height + 4095) & ~4095u);}
uint32_t icp_colour_end(const struct icp_colour *c) {return icp_colour_at(c) + c->stride * c->out_height / 2;}

static bool larger(const struct icp_colour *c)
{
    const struct icp_window w = window_of(c);
    return c->out_width << 8 > w.width || c->out_height << 8 > w.height;
}
static void config(volatile uint32_t *orders, const struct icp_colour *c)
{
    const uint32_t in = IcpAtConfig + InFull * 0x60, out = IcpAtConfig + OutDisplay * 0x60;       /* of seventy images of 0x60 bytes; the others: none */
    icp_word(orders, in, c->format ? c->format : IcpRaw10);
    icp_word(orders, in + 4, c->width);
    icp_word(orders, in + 8, c->height);
    icp_word(orders, in + 0xc, c->order);
    icp_word(orders, in + 0x40, raw_stride(c));
    icp_word(orders, in + 0x44, c->height);
    icp_word(orders, out, Nv12);
    icp_word(orders, out + 4, c->out_width);
    icp_word(orders, out + 8, c->out_height);
    icp_word(orders, out + 0x40, c->stride);
    icp_word(orders, out + 0x44, c->out_height);
    icp_word(orders, out + 0x48, c->stride);
    icp_word(orders, out + 0x4c, c->out_height / 2);
    icp_word(orders, IcpAtConfig + 0x1a4c, larger(c) ? IcpColourLargest << 16 : 0x10000);      /* at most this many times larger, in 1/65536 */
    icp_word(orders, IcpAtConfig + 0x1a50, 1);                   /* pictures in one order */
}
static void frame(volatile uint32_t *orders, const struct icp_colour *c)
{
    const uint32_t at = IcpColourAtFrame, set = at + 0xbc;       /* seventy images of 0x14 bytes, as above */
    icp_word(orders, at, ICP_ORDERS + IcpColourAtStrips);
    icp_word(orders, at + 4, ICP_ORDERS + IcpColourAtSettings);
    icp_word(orders, at + 0x10, ICP_ORDERS + IcpColourAtCommands);
    icp_word(orders, at + 0x18, 1);                              /* cores */
    icp_word(orders, at + 0x1c, 33333333);                       /* ns it may take */
    /* Lists of programs, one for each part of IPE, counted from here. All but one are at 0: a list with nothing in it. */
    icp_word(orders, at + 0x20, ICP_ORDERS + IcpColourAtPrograms);
    icp_word(orders, at + 0xa4, IcpColourAtList);                /* what works on the raw picture */
    icp_word(orders, at + 0xa8, 1);                              /* the picture's number */
    icp_word(orders, at + 0xb4, 1);                              /* not in real time */
    icp_word(orders, at + 0xb8, 1);                              /* pictures */
    icp_word(orders, set + InFull * 0x14, ICP_PIXELS + IcpAtInput);
    icp_word(orders, set + OutDisplay * 0x14, ICP_PIXELS + icp_colour_from(c));
    icp_word(orders, set + OutDisplay * 0x14 + 4, ICP_PIXELS + icp_colour_at(c));
}

/* ---- the strips. Scaling is in steps of 1/2^21 pixel: output pixel n lies at n * step of the input. ---- */
static uint32_t step_of(uint32_t in, uint32_t out) {return (uint32_t)(((uint64_t)in << 13) / out);}              /* in: 1/256 of a pixel */
static uint32_t step2_of(uint32_t in, uint32_t out) {return (uint32_t)((((uint64_t)in << 14) / (out / 2) + 1) >> 1);}        /* of colour: to the nearest */
static void scaler(volatile uint32_t *t, uint32_t at, uint32_t first, uint32_t last, uint32_t phase, uint32_t step, uint32_t out, bool on)
{
    icp_word(t, at, 1);                                          /* a cut before it, first and last */
    icp_word(t, at + 4, first | last << 16);
    icp_word(t, at + 0xc, phase);
    icp_word(t, at + 0x10, step);
    icp_word(t, at + 0x14, (uint32_t)on | (last - first + 1) << 16);
    icp_word(t, at + 0x18, out);
    icp_half(t, at + 0x1c, 3);                                   /* the finest interpolation */
}
static void cut(volatile uint32_t *t, uint32_t at, uint32_t last)
{
    icp_word(t, at, 1);
    icp_word(t, at + 4, last << 16);
}
/* Colour goes back to full size inside, wherever a later step might want it. */
static void chroma_up(volatile uint32_t *t, uint32_t at, uint32_t first, uint32_t last, uint32_t half_last, uint32_t rounding)
{
    icp_word(t, at, 1 | (last - first) << 16);
    icp_word(t, at + 4, (uint32_t)(first != 0) | rounding << 16);
    cut(t, at + 0xc, last);
    icp_half(t, at + 0x10, first);
    cut(t, at + 0x18, half_last);
}
static void window(volatile uint32_t *t, uint32_t at, uint32_t width, uint32_t height)      /* all of it */
{
    icp_word(t, at, width);
    icp_word(t, at + 4, height);
    icp_word(t, at + 0x10, width);
    icp_word(t, at + 0x14, height);
}
/* ---- making it larger: a step of its own before the scaler, which then only halves the colours. Each pixel that comes out is made from six across and four
 * down around its place; so many of them it takes in before the first one, and the outermost ones of the picture go on beyond its edges. ---- */
static int64_t place_of(uint32_t start, uint32_t step, uint32_t n) {return ((int64_t)start << 13) + (int64_t)n * step + step / 2 - (1 << 20);}      /* its middle */
struct enlarged {uint32_t first, last /* what it takes */, preload, phase, out;};
static uint32_t enlarged_count(uint32_t start, uint32_t step, uint32_t from, uint32_t least, uint32_t last, uint32_t behind)       /* all that its input is enough for */
{
    while ((int32_t)(place_of(start, step, from + least) >> 21) + (int32_t)behind <= (int32_t)last) ++least;
    return least;
}
/* What it needs for its pixels [from, to), of an input of `size`; taps: 6 across or 4 down. */
static struct enlarged enlarged_of(uint32_t start, uint32_t step, uint32_t from, uint32_t to, uint32_t size, uint32_t taps)
{
    const int32_t before = (int32_t)taps / 2 - 1;
    const int64_t place = place_of(start, step, from);
    const int32_t at = (int32_t)(place >> 21), end = (int32_t)(place_of(start, step, to - 1) >> 21) + before + 1;
    struct enlarged e = {at > before ? (uint32_t)(at - before) : 0, end < (int32_t)size ? (uint32_t)end : size - 1, 0, (uint32_t)place & ((1 << 21) - 1), to - from};
    e.preload = (uint32_t)(at - (int32_t)e.first + before + 2);
    if (e.last + 1 < size) e.out = enlarged_count(start, step, from, e.out, e.last, taps / 2);
    /* The lines of colour are pairs of these: with an odd number of lines the hardware waits for one more before the next strip. */
    while (taps == 4 && e.out % 2) {
        if (e.last + 1 < size) e.out = enlarged_count(start, step, from, e.out, ++e.last, taps / 2);
        else --e.out;
    }
    return e;
}
static void enlarge(volatile uint32_t *t, uint32_t at, uint32_t cut_at, const struct enlarged *e, uint32_t base, uint32_t step)
{
    const uint32_t both = (e->first - base) | (e->last - base) << 16;
    icp_word(t, at, (e->last - e->first + 1) | e->out << 16);
    icp_half(t, at + 4, e->preload);
    icp_word(t, at + 0x18, e->phase);
    icp_word(t, at + 0x1c, step);
    icp_word(t, at + 0x24, 1);                                   /* the cuts before it: brightness, colour, and once more */
    icp_word(t, at + 0x28, both);
    icp_word(t, at + 0x30, 1);
    icp_word(t, at + 0x34, both);
    icp_word(t, cut_at, 1);
    icp_word(t, cut_at + 4, both);
}
struct strip {uint32_t from, to /* of the output */, left, right /* read */, inside, need /* what the scaler takes */;};
/* Strip k from the left, of count. The window's input is shared out evenly. */
static struct strip strip_of(const struct icp_colour *c, uint32_t k, uint32_t count)
{
    const struct icp_window w = window_of(c);
    if (larger(c)) {                                             /* what comes out is shared out evenly */
        struct strip s = {c->out_width / 2 * k / count * 2, c->out_width / 2 * (k + 1) / count * 2, 0, 0, 0, 0};
        const struct enlarged e = enlarged_of(w.x, step_of(w.width, c->out_width), s.from, s.to, c->width, 6);
        s.left = s.inside = e.first > IcpColourOverlap ? (e.first - IcpColourOverlap) & ~3u : 0;
        s.need = e.last + 1;
        s.right = (s.need + IcpColourOverlap + 3) & ~3u;
        if (s.right > c->width) s.right = c->width;
        return s;
    }
    const uint32_t all = w.width >> 8, wide = (all + count) / (2 * count) * 2, across = step_of(w.width, c->out_width);
    const uint64_t half = (uint64_t)wide * c->out_width, unit = 2ull * all, start = (uint64_t)w.x << 13;      /* pairs of pixels, to the nearest */
    struct strip s = {(uint32_t)((half * k + unit / 2) / unit) * 2, (uint32_t)((half * (k + 1) + unit / 2) / unit) * 2, 0, c->width, 0, c->width};
    if (k + 1 == count) s.to = c->out_width;
    const uint32_t first = (uint32_t)((start + (uint64_t)s.from * across) >> 21);
    if (first > IcpColourOverlap) s.left = s.inside = (first - IcpColourOverlap) & ~3u;
    s.need = (uint32_t)((start + (uint64_t)s.to * across + (1 << 21) - 1) >> 21);
    s.right = (s.need + IcpColourOverlap + 3) & ~3u;
    if (s.need > c->width || (k + 1 == count && !c->window.width)) s.need = c->width;
    if (s.right > c->width) s.right = c->width;
    return s;
}
static uint32_t strip_count(const struct icp_colour *c)
{
    if (larger(c)) return (c->out_width + IcpColourWide - 1) / IcpColourWide;
    const uint32_t most = IcpStripWidth - 2 * IcpColourOverlap, all = window_of(c).width >> 8;
    uint32_t count = all <= IcpStripWidth ? 1 : (all + most - 1) / most;
    for (uint32_t k = 0; k < count; ++k) {
        const struct strip s = strip_of(c, k, count);
        if (s.right - s.left > IcpStripWidth) {++count; k = ~0u;}                 /* from the start, with one more */
    }
    return count;
}
void icp_colour_strips(volatile uint32_t *t, const struct icp_colour *c)
{
    const uint32_t count = strip_count(c), lines = c->height, pass = 0x44, zoom = 0x2fc0;
    const struct icp_window w = window_of(c);
    const bool smaller = c->window.width || c->out_width != c->width || c->out_height != c->height;
    const uint32_t across = step_of(w.width, c->out_width), across2 = step2_of(w.width, c->out_width);
    const uint32_t down = step_of(w.height, c->out_height), down2 = step2_of(w.height, c->out_height);
    const uint32_t top = w.y >> 8, part_y = (w.y & 255) << 13, under = (w.y + w.height + 255) >> 8, bottom = (under < lines ? under : lines) - 1;
    const uint64_t begin = (uint64_t)w.x << 13;
    const bool more = larger(c);
    const uint32_t most = (more ? c->out_width : c->width) / 160 + 4;                    /* not a rule of the hardware: the length of the table */
    uint32_t area = 0;
    icp_word(t, 0, 1);                                           /* new */
    icp_word(t, 4, Nv12);
    icp_word(t, 0x38, count | most << 16);                       /* strips used, and the most it could be */
    icp_word(t, 0x3c, IcpColourStripsHead + most * IcpColourStripSize);
    icp_word(t, 0x40, 1);                                        /* passes */
    chroma_up(t, pass + 0x3c, 0, lines - 1, lines / 2 - 1, 2);
    for (uint32_t i = 0; i < 2; ++i) {                           /* what is read, whole */
        icp_half(t, pass + 0x1e4 + i * 10, c->width);
        icp_half(t, pass + 0x1e6 + i * 10, lines);
    }
    icp_half(t, pass + 0x230 + 2, lines - 1);                    /* lines read, and written: images 0 and 20 of its own numbering */
    icp_half(t, pass + 0x230 + 20 * 4 + 2, c->out_height - 1);
    icp_half(t, pass + 0x230 + 28 * 4 + 2, 1);                   /* statistics: none, as the maker's library says it */
    icp_half(t, pass + 0x230 + 31 * 4 + 2, 9);
    icp_half(t, pass + 0x230 + 32 * 4 + 2, 1);
    cut(t, pass + 0x2f4 + 8 * 12, c->out_height - 1);            /* the last cuts, brightness and colour */
    cut(t, pass + 0x2f4 + 9 * 12, c->out_height / 2 - 1);
    cut(t, pass + 0x2f4 + 12 * 12, lines - 1);
    scaler(t, pass + 0x3fc, 0, lines - 1, 0, 2 << 21, lines, true);                       /* colour to half the size, after the matrix */
    if (more) {
        const struct enlarged e = enlarged_of(w.y, down, 0, c->out_height, lines, 4);
        enlarge(t, pass, pass + 0x2f4 + 13 * 12, &e, 0, down);
        icp_word(t, pass + 0x20, 1);
        scaler(t, pass + 0x3fc + 3 * 0x30, 0, c->out_height - 1, 0, 1 << 21, c->out_height, true);
        scaler(t, pass + 0x3fc + 4 * 0x30, 0, c->out_height - 1, 0, 2 << 21, c->out_height / 2, true);
    } else {
        scaler(t, pass + 0x3fc + 3 * 0x30, top, bottom, part_y, down, c->out_height, smaller);    /* the output's size: brightness, colour */
        scaler(t, pass + 0x3fc + 4 * 0x30, top, bottom, part_y, down2, c->out_height / 2, true);
    }
    icp_word(t, pass + 0x57c, 0x42);
    icp_word(t, pass + 0x580, count | 1 << 16);
    icp_word(t, pass + 0x584, IcpColourStripsHead - pass);
    icp_word(t, zoom + 4, 8);
    icp_word(t, zoom + 8, 8);
    for (uint32_t i = 0; i < 2; ++i) {
        window(t, zoom + 0x24 + i * 0x18, c->width, lines);
        for (uint32_t k = 0; k < 4; ++k) {                       /* the sizes for reducing noise, each a quarter of the one before, even */
            uint32_t w = c->width, h = lines;
            for (uint32_t n = 0; n < k; ++n) {w = ((w + 7) >> 2) & ~1u; h = ((h + 7) >> 2) & ~1u;}
            window(t, zoom + 0x54 + (i * 4 + k) * 0x18, w << 16, h << 16);
        }
        window(t, zoom + 0x12c + i * 0x48, c->width, lines);
    }
    if (more) {
        const struct enlarged x = enlarged_of(w.x, across, 0, 2, c->width, 6), y = enlarged_of(w.y, down, 0, 2, lines, 4);
        icp_word(t, zoom + 0x24c, 1);
        icp_word(t, zoom + 0x250, x.preload);
        icp_word(t, zoom + 0x254, y.preload);
        icp_word(t, zoom + 0x258, x.phase);
        icp_word(t, zoom + 0x25c, y.phase);
        icp_word(t, zoom + 0x260, across);
        icp_word(t, zoom + 0x264, down);
    }
    icp_word(t, zoom + 0x280, smaller && !more);
    icp_word(t, zoom + 0x284, more ? 1 << 21 : across);
    icp_word(t, zoom + 0x288, more ? 1 << 21 : down);
    icp_word(t, zoom + 0x28c, 3);
    icp_word(t, zoom + 0x290, 3);
    for (uint32_t i = 0; i < count; ++i) {                       /* the right one first */
        const uint32_t strip = IcpColourStripsHead + i * IcpColourStripSize, k = count - 1 - i;
        const struct strip s = strip_of(c, k, count);
        const uint32_t from = s.from, to = s.to, left = s.left, right = s.right, wide = right - left, out = to - from;
        const uint64_t start = begin + (uint64_t)from * across, start2 = begin + (uint64_t)(from / 2) * across2;
        const uint32_t first = (uint32_t)(start >> 21) - s.inside, last = s.need - 1 - s.inside, part = (1 << 21) - 1;
        icp_word(t, strip, left | (right - 1) << 16);
        icp_word(t, strip + 20 * 4, from | (to - 1) << 16);
        icp_half(t, strip + 28 * 4 + 2, 1023);
        icp_half(t, strip + 32 * 4 + 2, 255);
        if (!i) icp_half(t, strip + 10 * 4 + 2, 1);
        /* Is it the left one, the right one? Said of an inner strip, the steps take their own share off it, and nobody here knows how much; the block then
         * waits for ever. So all are said to be both: the edges are filled up instead, and what that spoils lies in the overlap. */
        icp_half(t, strip + 0xa8, 0x101);
        chroma_up(t, strip + 0xe8, s.inside - left, wide - 1, wide / 2 - 1, 1);     /* nothing is cut before the scaler: colour would be late by that */
        icp_word(t, strip + 0x534, wide * lines);
        cut(t, strip + 0x540 + 8 * 12, out - 1);
        cut(t, strip + 0x540 + 9 * 12, out / 2 - 1);
        cut(t, strip + 0x540 + 12 * 12, wide - 1);
        scaler(t, strip + 0x648, 0, wide - 1, 0, 2 << 21, wide, true);
        if (more) {
            const struct enlarged e = enlarged_of(w.x, across, from, to, c->width, 6);
            enlarge(t, strip + 0xac, strip + 0x540 + 13 * 12, &e, s.inside, across);
            scaler(t, strip + 0x648 + 3 * 0x30, 0, out - 1, 0, 1 << 21, out, true);
            scaler(t, strip + 0x648 + 4 * 0x30, 0, out - 1, 0, 2 << 21, out / 2, true);
            area += wide * lines;
            continue;
        }
        scaler(t, strip + 0x648 + 3 * 0x30, first, last, (uint32_t)start & part, across, out, smaller || count > 1);
        scaler(t, strip + 0x648 + 4 * 0x30, first, last, (uint32_t)start2 & part, across2, out / 2, true);
        area += wide * lines;
    }
    icp_word(t, 0x26fc, area);                                   /* sums: read, written, and all */
    icp_word(t, 0x2b24, c->out_width * c->out_height);
    icp_word(t, 0x2fbc, area);
}

/* ---- the steps that are on, and their numbers ---- */
static void settings(volatile uint32_t *orders)
{
    const uint32_t at = IcpColourAtSettings;
    icp_word(orders, at + 0x12c0, 0x3f800000);                   /* the smallest scale: 1.0 */
    /* The largest value that goes to memory, in steps of 8 bits there (as the maker's software sets it, says FuxiCamera): white next to black gets brighter than
     * white where the picture is enlarged, and 256 would be written as 0. For the picture for the screen, which is used, and the one for recording. */
    static const uint16_t limits[] = {0xe1c, 0xe24, 0xe2c, 0xe34};
    for (unsigned i = 0; i < 4; ++i) icp_word(orders, at + limits[i], 255);
    icp_word(orders, at + 0x1738, 1023);                         /* where colour gets half its size: none */
    icp_word(orders, at + 0x1740, 1023);
    icp_word(orders, at + 0x1760, 1);                            /* the missing colours are interpolated */
    icp_word(orders, at + 0x1788, 1);                            /* the matrix */
    icp_word(orders, at + 0xc4c, 1);                             /* colour lies on the pixels. Between them it loses one a row */
}
static bool program(volatile uint32_t *orders, const struct icp_matrix *m, const struct icp_recipe *recipe)
{
    static const uint32_t missing[4] = {128, 0, 8u << 22, 102};  /* the usual weights: how far to follow an edge */
    uint32_t matrix[18], size = 0;
    for (unsigned r = 0; r < 3; ++r) {
        uint32_t *row = &matrix[6 * r];
        /* It takes them as green, blue, red. */
        row[0] = ((uint32_t)m->by[r][1] & 0x1fff) | ((uint32_t)m->by[r][2] & 0x1fff) << 16;
        row[1] = (uint32_t)m->by[r][0] & 0x1fff;
        row[2] = (uint32_t)m->add[r] << 21;                      /* signed, 14 bits */
        row[3] = row[4] = 0;                                     /* taken off before; the smallest */
        row[5] = (uint32_t)IcpColourMost << 22;                  /* the largest */
    }
    const struct icp_run runs[] = {{0x4868, 4, missing, 0}, {0x4e68, 18, matrix, 0}};
    const uint32_t list = IcpColourAtPrograms + IcpColourAtList;
    uint32_t tables = IcpColourAtCommands, at = icp_commands(orders, IcpColourAtProgram, NULL, runs, 2);
    if (recipe) {
        for (uint32_t i = 0; i < recipe->setting_count; ++i) {
            if (recipe->settings[i].at & 3 || recipe->settings[i].at >= IcpColourSettingsSize) return false;
            icp_word(orders, IcpColourAtSettings + recipe->settings[i].at, recipe->settings[i].value);
        }
        for (uint32_t i = 0; i < recipe->run_count; ++i) {
            const struct icp_run *run = &recipe->runs[i];
            if (!run->count || run->count > 1024 || run->at & 3 || run->at >= 0xc000 || run->table > 255) return false;
            size += (run->table ? 12 : 8) + 4 * run->count;
        }
        if (at + size > IcpColourAtCommands) return false;
        at = icp_commands(orders, at, NULL, recipe->runs, recipe->run_count);
    }
    icp_program(orders, list, IcpColourAtProgram, at, IcpProgramGeneric);
    if (recipe) icp_program(orders, list, at, icp_commands(orders, at, &tables, recipe->runs, recipe->run_count), IcpProgramCurve);
    return true;
}
static bool fill(volatile uint32_t *orders, const struct icp_colour *c, const struct icp_matrix *matrix, const struct icp_recipe *recipe)
{
    for (uint32_t at = 0; at < IcpColourAtCommands; at += 4) icp_word(orders, at, 0);
    config(orders, c);
    frame(orders, c);
    settings(orders);
    icp_colour_strips(orders + IcpColourAtStrips / 4, c);
    return program(orders, matrix, recipe);
}
static bool allowed(const struct icp_colour *c)
{
    const struct icp_window w = window_of(c);
    if (c->width < 64 || c->width > 4096 || c->width % 4 || c->height < 48 || c->height > 4096 || c->height % 2 || c->order > 3 || c->format > 43) return false;
    if ((!c->in_stride && c->width % 64) || raw_stride(c) < c->width * raw_bytes(c) / 16 || raw_stride(c) % 4 || raw_stride(c) > IcpPictureMost / c->height) return false;
    if (w.width < 64 << 8 || w.height < 48 << 8 || w.width > c->width << 8 || w.height > c->height << 8 || w.x > (c->width << 8) - w.width || w.y > (c->height << 8) - w.height) return false;
    if (c->out_width % 2 || c->out_height % 2 || c->out_width > 4096 || c->out_height > 4096 || c->out_width << 11 < w.width || c->out_height << 11 < w.height) return false;
    /* One way larger and the other smaller has not been tried. */
    if (larger(c) && (c->out_width << 8 < w.width || c->out_height << 8 < w.height || c->out_width << 8 > w.width * IcpColourLargest || c->out_height << 8 > w.height * IcpColourLargest)) return false;
    return c->stride >= c->out_width && c->stride % 16 == 0 && c->stride <= 8192 && (c->out_at ? icp_colour_from(c) >= raw_stride(c) * c->height && icp_colour_from(c) % 4096 == 0 && c->room <= 0x10000000 && icp_colour_end(c) + IcpBehind + 4096 <= c->room
                                                                                             : icp_colour_end(c) + IcpBehind <= IcpAtScratch);
}
static struct icp_job job_of(const struct icp_colour *c)
{
    /* It wants a byte for every pixel that comes in and a little more, so its scratch memory takes all that is behind the picture. */
    const uint32_t scratch = (icp_colour_end(c) + IcpBehind + 4095) & ~4095u, room = c->room ? c->room : IcpPixels;
    return (struct icp_job){IcpColourStream, IcpColourConfig, IcpColourFrame, IcpColourDestroy, IcpColourAtFrame, 0x14, 0xbc + Scratch * 0x14,
                            IcpOrders - IcpColourAtCommands, scratch, scratch < room ? room - scratch : 0, true};
}
bool icp_colour_same(const struct icp_colour *a, const struct icp_colour *b)
{
    return a->width == b->width && a->height == b->height && a->out_width == b->out_width && a->out_height == b->out_height && a->stride == b->stride && a->in_stride == b->in_stride &&
           a->order == b->order && a->format == b->format && a->out_at == b->out_at && a->room == b->room;
}
int icp_colour_open(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_colour *c, struct icp_picture *p)
{
    *p = (struct icp_picture){0};
    if (!allowed(c) || !fill(orders, c, &icp_full_range, NULL)) return p->error = -22;
    const struct icp_job job = job_of(c);
    return p->error = icp_open(io, s, &job, p);
}
int icp_colour_next(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, const struct icp_colour *c, const struct icp_matrix *matrix,
                    const struct icp_recipe *recipe, struct icp_picture *p)
{
    if (p->error || !p->handle) return -22;
    if (!allowed(c) || !fill(orders, c, matrix, recipe)) return -22;       /* the session is none the worse for it */
    const struct icp_job job = job_of(c);
    return p->error = icp_frame(io, s, orders, &job, p);
}
int icp_colour_close(const struct icp_io *io, struct icp_state *s, const struct icp_colour *c, struct icp_picture *p)
{
    const struct icp_job job = job_of(c);
    const int rc = icp_finish(io, s, &job, p);
    p->handle = 0;
    return rc;
}
