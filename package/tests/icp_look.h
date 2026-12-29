/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pictures for IcpColour.c's tests, painted here, and what became of them. */
#include "../IcpColour.c"

enum {IcpPatches = 12, Patch = 24 /* pixels of the input at a patch's edge that count for nothing */};
/* Four by three patches, each of one colour; a picture that repeats every 256 pixels; bars of white, black and the strongest colours, 64 pixels wide and high. */
enum paint {Patches, Waves, Bars};
/* What came out inside each patch: the smallest and largest. wrong: pixels more than 2 from what they should be, first: the first of them. */
struct patches {uint8_t low[IcpPatches][3], high[IcpPatches][3]; uint32_t wrong, first;};
/* The same for the picture that repeats: rows and columns apart by its period differ by most, and that many pixels by more than 2. */
struct waves {uint32_t compared, wrong, most, first;};
/* Where the edges of patches lie, across and down, in 1/256 of a pixel from the picture's edge, and where they should; -1: not in it. */
struct edges {int32_t is[2], want[2];};
/* Of brightness and the two colours: places far above or far below what lies a few pixels to both sides, which the bars have nowhere; and the first. */
struct holes {uint32_t count[3], dark[3], x, y;};
static const uint16_t patches[IcpPatches][3] = {{0, 0, 0}, {128, 128, 128}, {512, 512, 512}, {1000, 1000, 1000}, {800, 100, 100}, {100, 800, 100}, {100, 100, 800},
                                             {700, 600, 100}, {100, 600, 700}, {700, 100, 600}, {300, 500, 900}, {60, 200, 400}};
/* Sixteen values of 10 bits: the upper eight of each, then what is left of several, the first one's lowest. */
static uint32_t pack(uint8_t *out, const uint16_t *value, uint32_t size, unsigned up)
{
    const uint32_t bits = size / 2;                              /* of a pixel */
    for (unsigned i = 0; i < 16; ++i) {
        if (size == 32) {out[2 * i] = (uint8_t)(value[i] << up); out[2 * i + 1] = (uint8_t)(value[i] << up >> 8); continue;}
        const uint32_t group = bits == 12 ? 2 : 4, more = bits - 8, place = i / group * (group * bits / 8), low = (uint32_t)value[i] << (bits - 10) & ((1u << more) - 1);
        if (!(i % group)) for (uint32_t n = 0; n < group * more / 8; ++n) out[place + group + n] = 0;
        out[place + i % group] = (uint8_t)(value[i] >> 2);
        const uint32_t at = i % group * more;
        out[place + group + at / 8] |= (uint8_t)(low << at % 8);
        if (at % 8 + more > 8) out[place + group + at / 8 + 1] |= (uint8_t)(low >> (8 - at % 8));
    }
    return size;
}
static unsigned patch_of(uint32_t x, uint32_t y, uint32_t width, uint32_t height) {return y * 3 / height * 4 + x * 4 / width;}
static void paint(volatile uint32_t *pixels, const struct icp_colour *c, enum paint what)
{
    uint32_t at = IcpAtInput;
    for (uint32_t y = 0; y < c->height; ++y) {
        at = IcpAtInput + y * raw_stride(c);
        for (uint32_t x = 0; x < c->width; x += 16) {
            uint16_t value[16];
            uint8_t bytes[32];
            for (unsigned i = 0; i < 16; ++i) {
                const uint32_t at_x = (x + i) % 256, slope = (at_x < 128 ? at_x : 255 - at_x) & ~3u;
                const uint16_t wave[3] = {(uint16_t)(100 + 6 * slope), (uint16_t)(at_x / 4 % 5 ? 700 : 300), (uint16_t)(900 - 6 * slope)};      /* slopes and stripes */
                static const uint16_t bars[8][3] = {{1023, 1023, 1023}, {0, 0, 0}, {0, 0, 1023}, {1023, 1023, 1023}, {1023, 0, 0}, {0, 0, 0}, {0, 1023, 0}, {0, 0, 1023}};
                const uint16_t *colour = what == Bars ? bars[((x + i) / 64 + y / 64 * 3) % 8] : what == Waves ? wave : patches[patch_of(x + i < c->width ? x + i : x, y, c->width, c->height)];
                const uint32_t line = (y ^ c->order >> 1) & 1, turned = (c->order ^ c->order >> 1) & 1;
                value[i] = colour[line + ((i ^ turned) & 1)];
            }
            const uint32_t size = pack(bytes, value, raw_bytes(c), c->format == IcpBayer12 ? 2 : 4);
            for (unsigned i = 0; i < size; i += 4, at += 4) {
                icp_word(pixels, at, (uint32_t)bytes[i] | (uint32_t)bytes[i + 1] << 8 | (uint32_t)bytes[i + 2] << 16 | (uint32_t)bytes[i + 3] << 24);
            }
        }
    }
    for (at = icp_colour_from(c); at < icp_colour_end(c) + IcpBehind; at += 4) icp_word(pixels, at, IcpUntouched);
}
static void colour_want(const struct icp_matrix *m, unsigned patch, uint8_t *yuv)
{
    const uint16_t *colour = patches[patch];
    for (unsigned r = 0; r < 3; ++r) {
        const int32_t v = ((m->by[r][0] * colour[0] + m->by[r][1] * colour[1] + m->by[r][2] * colour[2]) >> 10) + m->add[r];
        yuv[r] = (uint8_t)((v < 0 ? 0 : v > 1023 ? 1023 : v) >> 2);
    }
}
static void colour_waves(const volatile uint32_t *pixels, const struct icp_colour *c, struct waves *seen)
{
    const uint32_t period = (256u << 8) * c->out_width / window_of(c).width, y = c->out_height / 2 & ~1u;          /* every row is alike */
    *seen = (struct waves){0, 0, 0, ~0u};
    for (unsigned plane = 0; plane < 2; ++plane) for (uint32_t x = 16; x + period + 16 < c->out_width; ++x) {
        const uint32_t row = plane ? icp_colour_at(c) + y / 2 * c->stride : icp_colour_from(c) + y * c->stride, a = row + x, b = a + period;
        const int apart = (int)(uint8_t)(pixels[a / 4] >> 8 * (a & 3)) - (int)(uint8_t)(pixels[b / 4] >> 8 * (b & 3));
        const uint32_t by = (uint32_t)(apart < 0 ? -apart : apart);
        ++seen->compared;
        if (by > seen->most) seen->most = by;
        if (by <= 2) continue;
        if (!seen->wrong++) seen->first = plane << 31 | x;
    }
}
/* Halfway from one patch to the next: across from the second grey to the third in the top row, down from the first patch to the one below it. */
static void colour_edges(const volatile uint32_t *pixels, const struct icp_colour *c, const struct icp_matrix *matrix, struct edges *e)
{
    const struct icp_window w = window_of(c);
    for (unsigned d = 0; d < 2; ++d) {
        const uint32_t size = d ? c->height : c->width, out = d ? c->out_height : c->out_width, start = d ? w.y : w.x, span = d ? w.height : w.width, border = d ? (c->height + 2) / 3 : c->width / 2;
        const uint32_t other = d ? c->out_width : c->out_height, other_start = d ? w.x : w.y, other_span = d ? w.width : w.height, middle = d ? c->width / 8 : c->height / 6;
        uint8_t a[3], b[3];
        e->is[d] = e->want[d] = -1;
        (void)size;
        colour_want(matrix, d ? 0 : 1, a);
        colour_want(matrix, d ? 4 : 2, b);
        if (middle << 8 <= other_start || middle << 8 >= other_start + other_span || border << 8 <= start + (16 << 8) || (border + 16) << 8 >= start + span) continue;
        e->want[d] = (int32_t)((uint64_t)((border << 8) - start) * out * 256 / span);
        const uint32_t line = (uint32_t)((uint64_t)((middle << 8) - other_start) * other / other_span), half = ((uint32_t)a[0] + b[0]) * 128;
        uint32_t before = 0;
        for (uint32_t i = 0; i < out; ++i) {
            const uint32_t at = icp_colour_from(c) + (d ? i * c->stride + line : line * c->stride + i), v = (pixels[at / 4] >> 8 * (at & 3) & 255) << 8;
            if (i && before < half && v >= half) {e->is[d] = (int32_t)((i - 1) * 256 + 128 + (half - before) * 256 / (v - before)); break;}
            before = v;
        }
    }
}
static void colour_look(const volatile uint32_t *pixels, const struct icp_colour *c, const struct icp_matrix *matrix, struct patches *seen)
{
    const struct icp_window w = window_of(c);
    uint8_t want[IcpPatches][3];
    for (unsigned p = 0; p < IcpPatches; ++p) {
        colour_want(matrix, p, want[p]);
        for (unsigned i = 0; i < 3; ++i) {seen->low[p][i] = 255; seen->high[p][i] = 0;}
    }
    seen->wrong = 0;
    seen->first = ~0u;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const uint32_t from = plane ? icp_colour_at(c) : icp_colour_from(c), wide = c->out_width >> plane, high = c->out_height >> plane;
        for (uint32_t y = 0; y < high; ++y) for (uint32_t x = 0; x < wide; ++x) {
            /* Where it comes from; not near the edge of a patch. */
            const uint32_t across = (w.x + (uint32_t)((uint64_t)w.width * x / wide)) >> 8, down = (w.y + (uint32_t)((uint64_t)w.height * y / high)) >> 8;
            const unsigned p = patch_of(across, down, c->width, c->height);
            if (across < Patch || across + Patch >= c->width || down < Patch || down + Patch >= c->height || patch_of(across - Patch, down - Patch, c->width, c->height) != p ||
                patch_of(across + Patch, down + Patch, c->width, c->height) != p) continue;
            for (unsigned i = 0; i <= plane; ++i) {
                const uint32_t at = from + y * c->stride + (x << plane) + i;
                const uint8_t v = (uint8_t)(pixels[at / 4] >> 8 * (at & 3));
                if (v < seen->low[p][plane + i]) seen->low[p][plane + i] = v;
                if (v > seen->high[p][plane + i]) seen->high[p][plane + i] = v;
                const int apart = (int)v - want[p][plane + i];
                if (apart >= -2 && apart <= 2) continue;
                if (!seen->wrong++) seen->first = plane << 31 | y << 16 | x;
            }
        }
    }
}

static void colour_holes(const volatile uint32_t *pixels, const struct icp_colour *c, struct holes *h)
{
    *h = (struct holes){{0, 0, 0}, {0, 0, 0}, 0, 0};
    for (unsigned plane = 0; plane < 3; ++plane) {
        const volatile uint8_t *base = (const volatile uint8_t *)pixels + (plane ? icp_colour_at(c) + plane - 1 : icp_colour_from(c));
        const uint32_t step = plane ? 2 : 1, width = c->out_width / step, height = c->out_height / step, far = plane ? 6 : 12;
        for (uint32_t y = far; y + far < height; y += 3) for (uint32_t x = far; x + far < width; ++x) {
            const volatile uint8_t *at = base + y * c->stride + x * step;
            const int v = *at;
            for (unsigned d = 0; d < 2; ++d) {
                const uint32_t to = d ? far * c->stride : far * step;
                const int a = v - at[to], b = v - *(at - to);
                if (!((a > 90 && b > 90) || (a < -90 && b < -90))) continue;
                if (!h->count[0] && !h->count[1] && !h->count[2]) {h->x = x * step; h->y = y * step;}
                ++h->count[plane];
                if (a < 0) ++h->dark[plane];
                break;
            }
        }
    }
}
/* One picture in a session of its own; only an error of the hardware or a word behind the picture counts as wrong. */
static int colour_once(const struct icp_io *io, struct icp_state *s, volatile uint32_t *orders, volatile uint32_t *pixels, const struct icp_colour *c, enum paint what, struct icp_picture *p)
{
    int rc = icp_colour_open(io, s, orders, c, p);
    if (rc == -22) return rc;
    if (!rc) {
        paint(pixels, c, what);
        rc = icp_colour_next(io, s, orders, c, &icp_full_range, NULL, p);
        for (uint32_t at = icp_colour_from(c); at < icp_colour_end(c); at += 4) p->written += pixels[at / 4] != IcpUntouched;
        for (uint32_t at = icp_colour_end(c); at < icp_colour_end(c) + IcpBehind; at += 4) p->outside += pixels[at / 4] != IcpUntouched;
        if (!rc && (p->outside || !p->written)) p->error = -74;
    }
    return icp_colour_close(io, s, c, p);
}
