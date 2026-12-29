/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See CameraHw.h. The numbers: Linux's camcc-milos.c and gcc-milos.c (clocks), csid-340.c and vfe-340.c (receiver and writer, whose layout this
 * chip's "665" shares at other offsets), imx355.c and s5kjn5.c (the sensors'); Nothing's kernel sources for this phone: the 665's offsets, the PHY's
 * values (version 2.2.1) and the regulator chip WL28681; the stock devicetree: wiring and voltages. */
#include "CameraHw.h"
#ifdef KERNEL
int snprintf(char *, size_t, const char *, ...) __attribute__((format(printf, 3, 4)));   /* libkern.h clashes with osfmk's types in C */
#else
#include <stdio.h>
#endif
#include <string.h>

#define OFF (1u << 31)
#define IO (&io->ops)

static uint32_t rd(const struct camera_io *io, uint32_t region, uint32_t at) {return io->ops.rd32(io->ops.ctx, region, at);}
static void wr(const struct camera_io *io, uint32_t region, uint32_t at, uint32_t value) {io->ops.wr32(io->ops.ctx, region, at, value);}
static void update(const struct camera_io *io, uint32_t region, uint32_t at, uint32_t mask, uint32_t value)
{
    wr(io, region, at, (rd(io, region, at) & ~mask) | value);
}
static void pause_us(const struct camera_io *io, uint32_t us) {io->ops.udelay(io->ops.ctx, us);}
/* Waits until the bits of mask read value: up to 20 ms. */
static bool until(const struct camera_io *io, uint32_t region, uint32_t at, uint32_t mask, uint32_t value)
{
    for (unsigned i = 0; i < 2000; ++i) {
        if ((rd(io, region, at) & mask) == value) return true;
        pause_us(io, 10);
    }
    return false;
}
static int fail(struct camera_state *s, int step, int error, uint32_t at, uint32_t value)
{
    if (!s->error) {s->step = step; s->error = error; s->at = at; s->value = value;}
    return error;
}
static void step(const struct camera_io *io, struct camera_state *s, int number, const char *name)
{
    if (s->error) return;
    s->step = number;
    io->say(io->context, name);
}

/* ---- pins: 0 function 7:2, drive 8:6, output 9 of the first register; the second holds the level (bit 1). 11 and 12: a pin that can also
 * belong to another processor, and that it is ours. ---- */
enum {PullNone = 0, PullDown = 1, PullUp = 3};
static void pin(const struct camera_io *io, unsigned gpio, unsigned function, unsigned pull, int output)
{
    const uint32_t old = rd(io, CameraTlmm, gpio * 0x1000u);
    if (output >= 0) wr(io, CameraTlmm, gpio * 0x1000u + 4, output ? 2 : 0);
    wr(io, CameraTlmm, gpio * 0x1000u, (old & ~0x3ffu) | (old & 1u << 11 ? 1u << 12 : 0) | pull | function << 2 | (output >= 0 ? 1u << 9 : 0));
}

/* ---- the two regulator chips (WL28681): outputs 1 and 2 from 0.496 V, 3 to 7 from 1.372 V, in steps of 8 mV ---- */
#define CHIP_FIRST 0x35u     /* both answer here after a reset; the second one is then told to move */
#define CHIP_SECOND 0x61u
#define CHIP_ON 0x80u        /* in the register of the outputs that are on (3): the chip itself, on after a reset; without it no output is */
static uint8_t chip_address(unsigned chip) {return chip ? CHIP_SECOND : CHIP_FIRST;}
int camera_rail_code(unsigned output, unsigned millivolts)
{
    const unsigned base = output <= 2 ? 496 : 1372, first = output <= 2 ? 61 : 1;
    if (output < 1 || output > 7 || millivolts < base || millivolts > (output <= 2 ? 1300u : 3100u) || (millivolts - base) % 8) return -1;
    return (int)((millivolts - base) / 8 + first);
}
/* Their I2C by hand, about 40 kHz: gpio 32 data, 33 clock, low or left to the pull-up. The engine these pins belong to is shared with other
 * processors of the chip in the stock system, and this needs none of its clocks, firmware or owner. An FM radio, an LED driver and a further
 * regulator chip are on the same lines and are never addressed. */
enum {BusData = 32, BusClock = 33};
static void line(const struct camera_io *io, unsigned gpio, bool high) {pin(io, gpio, 0, PullUp, high ? -1 : 0); pause_us(io, 6);}
static bool level(const struct camera_io *io, unsigned gpio) {return rd(io, CameraTlmm, gpio * 0x1000u + 4) & 1;}
static bool clock_high(const struct camera_io *io)
{
    line(io, BusClock, true);
    for (unsigned i = 0; i < 200; ++i) {if (level(io, BusClock)) {pause_us(io, 6); return true;} pause_us(io, 5);}   /* the other side may hold it */
    return false;
}
static bool bus_begin(const struct camera_io *io)      /* also again, without a stop: data falls while the clock is high */
{
    line(io, BusData, true);
    if (!clock_high(io)) return false;
    for (unsigned i = 0; i < 9 && !level(io, BusData); ++i) {line(io, BusClock, false); if (!clock_high(io)) return false;}   /* one still sends */
    if (!level(io, BusData)) return false;
    line(io, BusData, false);
    line(io, BusClock, false);
    return true;
}
static void bus_end(const struct camera_io *io)
{
    line(io, BusData, false);
    clock_high(io);
    line(io, BusData, true);
}
/* Eight bits and the answer, both ways; a byte read is sent as 0xff. Returns the nine bits seen, or -1 for a stuck clock. */
static int bus_byte(const struct camera_io *io, unsigned nine)
{
    int seen = 0;
    for (unsigned i = 9; i--;) {
        line(io, BusData, nine >> i & 1);
        if (!clock_high(io)) return -1;
        seen = seen << 1 | level(io, BusData);
        line(io, BusClock, false);
    }
    return seen;
}
static int bus_transfer(const struct camera_io *io, uint8_t address, const uint8_t *out, unsigned n, uint8_t *in, unsigned m)
{
    int seen = 0;
    if (!bus_begin(io)) return -60;
    for (unsigned i = 0; i <= n && !(seen & 1); ++i) seen = bus_byte(io, (i ? out[i - 1] : 2u * address) << 1 | 1);
    if (m && !(seen & 1)) {
        if (!bus_begin(io)) return -60;
        seen = bus_byte(io, (2u * address + 1) << 1 | 1);
        for (unsigned i = 0; i < m && !(seen & 1); ++i) {
            const int got = bus_byte(io, 0xff << 1 | (i + 1 == m));
            if (got < 0) {seen = got; break;}
            in[i] = (uint8_t)(got >> 1);
        }
    }
    bus_end(io);
    return seen < 0 ? -60 : seen & 1 ? -6 : 0;
}
static int chip_read(const struct camera_io *io, unsigned chip, uint8_t reg, uint8_t *value)
{
    return bus_transfer(io, chip_address(chip), &reg, 1, value, 1);
}
static int chip_write(const struct camera_io *io, unsigned chip, uint8_t reg, uint8_t value)
{
    const uint8_t b[2] = {reg, value};
    return bus_transfer(io, chip_address(chip), b, 2, NULL, 0);
}
static void supplies_off(const struct camera_io *io, const struct camera_state *s)
{
    io->reset(io->context, 1, false);   /* a chip in reset has its outputs off */
    io->reset(io->context, 0, false);
    io->sleep(io->context, 10);
    for (unsigned i = 0; i < 2; ++i) {      /* as they were: the boot loader leaves both as outputs */
        wr(io, CameraTlmm, (BusData + i) * 0x1000u + 4, s->bus[2 * i + 1] & 2);
        wr(io, CameraTlmm, (BusData + i) * 0x1000u, s->bus[2 * i]);
    }
}
static int supplies(const struct camera_io *io, struct camera_state *s)
{
    step(io, s, CameraStepSupplies, "the regulator chips");
    int rc = io->reset(io->context, 0, false);
    if (!rc) rc = io->reset(io->context, 1, false);
    if (rc) return fail(s, CameraStepSupplies, rc, 0, 0);
    io->sleep(io->context, 10);
    /* The second one alone, to give it its own address; then the first one. */
    if ((rc = io->reset(io->context, 1, true))) return fail(s, CameraStepSupplies, rc, 1, 0);
    io->sleep(io->context, 11);
    const uint8_t move[2] = {0x12, 0x02};
    if ((rc = bus_transfer(io, CHIP_FIRST, move, 2, NULL, 0))) return fail(s, CameraStepSupplies, rc, CHIP_FIRST, 1);
    uint8_t there = 0;
    if ((rc = chip_read(io, 1, 0, &there))) return fail(s, CameraStepSupplies, rc, CHIP_SECOND, 2);
    if (!bus_transfer(io, CHIP_FIRST, move, 1, &there, 1)) return fail(s, CameraStepSupplies, -17, CHIP_FIRST, 3);   /* it answers at both: not moved */
    if ((rc = io->reset(io->context, 0, true))) return fail(s, CameraStepSupplies, rc, 0, 1);
    io->sleep(io->context, 11);
    for (unsigned chip = 0; chip < 2; ++chip) {
        uint8_t *c = s->chip[chip];
        if ((rc = chip_read(io, chip, 0, &c[0])) || (rc = chip_read(io, chip, 1, &c[1])) || (rc = chip_read(io, chip, 3, &c[2])))
            return fail(s, CameraStepSupplies, rc, chip_address(chip), 4);
        c[3] = 1;
        if (c[2] & 0x7f) return fail(s, CameraStepSupplies, -16, chip_address(chip), c[2]);   /* outputs on after a reset: not what we know */
    }
    return 0;
}
struct rail {uint8_t chip, output; uint16_t millivolts;};
static int rail_on(const struct camera_io *io, struct camera_state *s, const struct rail *r)
{
    const int code = camera_rail_code(r->output, r->millivolts);
    uint8_t back = 0, on = 0;
    if (code < 0) return fail(s, CameraStepPower, -22, r->output, r->millivolts);
    int rc = chip_write(io, r->chip, (uint8_t)(3 + r->output), (uint8_t)code);
    if (!rc) rc = chip_read(io, r->chip, (uint8_t)(3 + r->output), &back);
    if (rc) return fail(s, CameraStepPower, rc, chip_address(r->chip), r->output);
    if (back != code) return fail(s, CameraStepPower, -5, 3u + r->output, back);   /* never a voltage that did not read back */
    const uint8_t bit = (uint8_t)(1u << (r->output - 1));
    if ((rc = chip_read(io, r->chip, 3, &on)) || (rc = chip_write(io, r->chip, 3, (uint8_t)(on | CHIP_ON | bit))))
        return fail(s, CameraStepPower, rc, chip_address(r->chip), 3);
    io->sleep(io->context, 2);
    if ((rc = chip_read(io, r->chip, 3, &on))) return fail(s, CameraStepPower, rc, chip_address(r->chip), 3);
    if (!(on & bit)) return fail(s, CameraStepPower, -5, 3, on);        /* the chip switched it off again: too much current */
    return 0;
}
static void rail_off(const struct camera_io *io, const struct rail *r)
{
    uint8_t on = 0;
    if (!chip_read(io, r->chip, 3, &on)) chip_write(io, r->chip, 3, (uint8_t)(on & ~(1u << (r->output - 1))));
    io->sleep(io->context, 1);
}

/* ---- clocks ---- */
static const uint32_t gcc_camera[] = {0x26004, 0x26018, 0x2601c, 0x26010, 0x26014};   /* registers, XO (2), the ways to the memory (2) */
enum {CameraReset = 0x26000, Domain = 0x25004, DomainClock = 0x25038, SleepClock = 0x2505c, Pll0 = 0, Pll2 = 0x2000, Pll4 = 0x4000};
enum {CameraMaxPlls = 3};
struct value {uint8_t at; uint32_t value;};
static const struct value pll0[] = {{0x10, 0x4444003e}, {0x14, 0x8000}, {0x20, 0x20485699}, {0x24, 0x00182261}, {0x28, 0x82aa299c}, {0x18, 0x8400},
                                    {0x1c, 5}, {0x30, 3}, {0x34, 0x9000}, {0x38, 0x34}};      /* 1200 MHz; 600 (even), 400 (odd) */
static const struct value pll4[] = {{0x10, 0x44440024}, {0x14, 0x7555}, {0x20, 0x20485699}, {0x24, 0x00182261}, {0x28, 0x82aa299c}, {0x18, 0x400},
                                    {0x1c, 5}, {0x30, 3}, {0x34, 0x9000}, {0x38, 0x34}};      /* 700 MHz; 350 (even) */
static const struct value pll2[] = {{0x1c, 0x10000030}, {0x20, 0x80890263}, {0x24, 0x217}, {0x10, 0x32}, {0x14, 1}, {0x18, 0x00100000}};   /* 960 MHz */
static const struct value pll4_fast[] = {{0x10, 0x4444003b}, {0x14, 0x6000}, {0x20, 0x20485699}, {0x24, 0x00182261}, {0x28, 0x82aa299c}, {0x18, 0x400},
                                    {0x1c, 5}, {0x30, 3}, {0x34, 0x9000}, {0x38, 0x34}};      /* 1140 MHz; 570 (even) */
/* Source, 2 * divider - 1. */
struct root {uint32_t at; uint8_t source, divider;};
static const struct root roots[] = {
    {0x25020, 0, 1},      /* XO */
    {0x1a04c, 6, 14},     /* registers, slow: 80 MHz */
    {0x1a030, 6, 11},     /* registers, fast: 100 */
    {0x2401c, 6, 3},      /* the camera's network: 300 */
    {0x21004, 6, 31}, {0x22004, 6, 31},   /* I2C: 37.5 */
    {0x1c05c, 6, 3},      /* PHY to receiver: 300 */
    {0x19004, 6, 3}, {0x19028, 6, 3}, {0x1904c, 6, 3}, {0x19070, 6, 3},   /* the PHYs' timers: 300 */
    {0x1c030, 6, 3},      /* CSID 0: 300 */
    {0x1c004, 2, 1},      /* TFE 0: 350 */
};
/* What must run before its registers are touched, then what only the pictures need. */
struct branch {uint32_t at; bool essential;};
static const struct branch branches[] = {
    {0x2501c, false}, {0x25040, false}, {0x25018, true}, {0x23004, true}, {0x2101c, true}, {0x2201c, true},
    {0x24034, false}, {0x24010, false}, {0x24004, false}, {0x2404c, false},
};
static const struct branch stream_branches[] = {
    {0x1c078, true}, {0x1c01c, true}, {0x1c048, true}, {0x1c074, true},     /* then each PHY's two: phy_branch() */
};
#define COUNT(a) (sizeof (a) / sizeof *(a))

static bool pll_on(const struct camera_io *io, uint32_t pll, const struct value *v, size_t count, bool lucid)
{
    const uint32_t mode = rd(io, CameraCc, pll);
    const uint32_t user = pll + (lucid ? 0x18 : 0x14);
    if (mode & OFF && mode & 1 && rd(io, CameraCc, pll + 4) & 1) return true;
    update(io, CameraCc, pll, 1, 0);
    wr(io, CameraCc, pll + 4, 0);
    for (size_t i = 0; i < count; ++i) wr(io, CameraCc, pll + v[i].at, v[i].value);
    if (lucid) update(io, CameraCc, pll, 4, 4);
    else update(io, CameraCc, pll, 7, 6);
    pause_us(io, 10);
    wr(io, CameraCc, pll + 4, 1);
    if (!until(io, CameraCc, pll, OFF, OFF)) return false;
    update(io, CameraCc, user, lucid ? 7 : 1, lucid ? 7 : 1);
    update(io, CameraCc, pll, 1, 1);
    return true;
}
static void pll_off(const struct camera_io *io, uint32_t pll, bool lucid)
{
    update(io, CameraCc, pll, 1, 0);
    update(io, CameraCc, pll + (lucid ? 0x18 : 0x14), lucid ? 7 : 1, 0);
    wr(io, CameraCc, pll + 4, 0);
}
/* A root clock: with n, also multiplied by 1/n. */
static bool root_set(const struct camera_io *io, uint32_t at, unsigned source, unsigned divider, unsigned n)
{
    if (n) {
        wr(io, CameraCc, at + 8, 1);
        wr(io, CameraCc, at + 0xc, ~(n - 1) & 0xff);
        wr(io, CameraCc, at + 0x10, ~n & 0xff);
    }
    wr(io, CameraCc, at + 4, source << 8 | divider | (n ? 2u << 12 : 0));
    update(io, CameraCc, at, 1, 1);
    return until(io, CameraCc, at, 1, 0);
}
static int branch_on(const struct camera_io *io, struct camera_state *s, uint32_t region, uint32_t at, bool essential)
{
    const uint32_t old = rd(io, region, at);
    wr(io, region, at, old | 1);
    if (old & 2 || until(io, region, at, OFF, 0)) return 0;    /* bit 1: the hardware stops it when idle */
    if (!essential) {s->stopped = at; return 0;}
    return fail(s, CameraStepClocks, -60, at, rd(io, region, at));
}
static int clocks_on(const struct camera_io *io, struct camera_state *s)
{
    step(io, s, CameraStepRails, "the chip's rails for the camera");
    int rc = io->rails(io->context);
    if (rc) return fail(s, CameraStepRails, rc, 0, 0);
    step(io, s, CameraStepClocks, "the camera's clocks");
    if (rd(io, CameraGcc, CameraReset) & 1) {wr(io, CameraGcc, CameraReset, 0); pause_us(io, 10);}
    for (size_t i = 0; i < COUNT(gcc_camera); ++i) {
        if (i < 3) {if ((rc = branch_on(io, s, CameraGcc, gcc_camera[i], true))) return rc;}
        else update(io, CameraGcc, gcc_camera[i], 1, 1);        /* these do not tell whether they run (Linux: BRANCH_HALT_SKIP) */
    }
    /* From here on the clock controller of the camera answers. */
    update(io, CameraCc, DomainClock, 1, 1);
    update(io, CameraCc, SleepClock, 1, 1);
    update(io, CameraCc, Domain, 0xfffu << 12 | 7, 2u << 20 | 2u << 16 | 0xfu << 12);
    if (!until(io, CameraCc, Domain + 4, 1u << 16, 1u << 16)) return fail(s, CameraStepClocks, -60, Domain, rd(io, CameraCc, Domain));
    pause_us(io, 10);
    update(io, CameraCc, Domain, 1u << 11, 1u << 11);   /* registers keep their values */
    s->gdsc = rd(io, CameraCc, Domain);
    if (!pll_on(io, Pll0, pll0, COUNT(pll0), true)) return fail(s, CameraStepClocks, -60, Pll0, rd(io, CameraCc, Pll0));
    if (!pll_on(io, Pll2, pll2, COUNT(pll2), false)) return fail(s, CameraStepClocks, -60, Pll2, rd(io, CameraCc, Pll2));
    if (!pll_on(io, Pll4, pll4, COUNT(pll4), true)) return fail(s, CameraStepClocks, -60, Pll4, rd(io, CameraCc, Pll4));
    for (size_t i = 0; i < COUNT(roots); ++i)
        if (!root_set(io, roots[i].at, roots[i].source, roots[i].divider, 0)) return fail(s, CameraStepClocks, -61, roots[i].at, rd(io, CameraCc, roots[i].at));
    for (size_t i = 0; i < COUNT(branches); ++i)
        if ((rc = branch_on(io, s, CameraCc, branches[i].at, branches[i].essential))) return rc;
    return 0;
}
static void clocks_off(const struct camera_io *io, const struct camera_state *s)
{
    if (!(rd(io, CameraGcc, gcc_camera[0]) & OFF)) {            /* else its registers do not answer: it never came up */
        for (size_t i = COUNT(branches); i--;) update(io, CameraCc, branches[i].at, 1, 0);
        for (size_t i = COUNT(roots); i--;) root_set(io, roots[i].at, 0, 1, 0);     /* parked on XO before the PLLs stop */
        pll_off(io, Pll4, true);
        pll_off(io, Pll2, false);
        pll_off(io, Pll0, true);
        update(io, CameraCc, Domain, 1, 1);
        until(io, CameraCc, Domain + 4, 1u << 15, 1u << 15);
    }
    for (size_t i = COUNT(gcc_camera); i--;)
        if (!(s->gcc[1 + i] & 1)) update(io, CameraGcc, gcc_camera[i], 1, 0);    /* as the survey found them */
}

/* ---- the camera modules ---- */
struct module {
    const char *name;
    uint32_t cci;                                     /* the I2C engine, and which of its two buses */
    uint8_t master, clock, clock_pin, reset_pin, phy;
    bool trios;                                       /* a link of three wires a lane (C-PHY), three lanes; else four pairs (D-PHY) */
    uint8_t settle;                                   /* of a lane, in the timer's periods */
    uint8_t address;
    uint16_t id_register, id;
    uint8_t rails;
    struct rail rail[4];                              /* in the order they are switched on */
    struct rail motor;                                /* of the lens; 0 mV: it does not move */
    bool built_in;                                    /* the settings are here, and the gain is Sony's */
    uint16_t lines;                                   /* the longest exposure */
    uint32_t line_ns;
    struct camera_shape shape;
};
static const struct module modules[Cameras] = {
    {"ultrawide", CameraCci1, 1, 3, 86, 43, 3, false, 22, 0x1a, 0x0016, 0x0355, 3, {{1, 4, 2700}, {0, 4, 1804}, {1, 2, 1200}}, {0, 0, 0}, true, 5214, 6400,
        {CAMERA_WIDTH, CAMERA_HEIGHT, CAMERA_LINE, CameraRedFirst, false}},
    {"tele", CameraCci1, 0, 2, 85, 42, 2, true, 23, 0x2d, 0x0000, 0x38e5, 3, {{0, 4, 1804}, {1, 1, 1000}, {1, 3, 2204}}, {1, 5, 2804}, false, 4844 - 16, 6872,
        {4096, 3072, 5120, CameraGreenBlue, false}},
    {"main", CameraCci0, 0, 0, 83, 40, 0, true, 26, 0x10, 0x0000, 0x08e9, 4, {{0, 4, 1804}, {0, 1, 1048}, {0, 3, 2804}, {0, 6, 3004}}, {0, 5, 3100}, false, 6528 - 16, 5093,
        {4080, 3072, 5100, CameraGreenRed, false}},
    {"front", CameraCci0, 1, 1, 84, 41, 1, false, 20, 0x3d, 0x0000, 0x4841, 3, {{0, 4, 1804}, {0, 2, 1056}, {0, 7, 2804}}, {0, 0, 0}, false, 5142 - 16, 6478,
        {3280, 2464, 4100, CameraGreenBlue, true}},      /* iOS expects its top where the rear cameras have theirs */
};
bool camera_shape(unsigned which, struct camera_shape *shape)
{
    if (which >= Cameras) return false;
    *shape = modules[which].shape;
    return true;
}
/* The writer counts in 16 bytes; at most every line of a frame is filled up to that. */
static uint32_t frame_bytes(const struct module *m) {return ((m->shape.line + 15u) & ~15u) * m->shape.height;}
static uint32_t phy_branch(const struct module *m, unsigned i) {return 0x1901c + m->phy * 0x24u + i * 4;}   /* the timer's, its own */
static uint32_t module_root(const struct module *m) {return 0x18004 + m->clock * 0x20u;}
static uint32_t module_branch(const struct module *m) {return 0x1801c + m->clock * 0x20u;}
static void module_off(const struct camera_io *io, const struct camera_state *s, const struct module *m)
{
    pin(io, m->reset_pin, 0, PullDown, 0);
    io->sleep(io->context, 1);
    update(io, CameraCc, module_branch(m), 1, 0);
    root_set(io, module_root(m), 0, 1, 0);
    pin(io, m->clock_pin, 0, PullDown, -1);
    for (unsigned i = m->rails; i--;) {
        bool shared = false;                          /* the 1.8 V of all four */
        for (unsigned k = 0; k < Cameras; ++k) for (unsigned j = 0; j < modules[k].rails; ++j)
            if (&modules[k] != m && s->stage[k] && modules[k].rail[j].chip == m->rail[i].chip && modules[k].rail[j].output == m->rail[i].output) shared = true;
        if (!shared) rail_off(io, &m->rail[i]);
    }
}
static int module_power(const struct camera_io *io, struct camera_state *s, const struct module *m)
{
    step(io, s, CameraStepPower, "power for a camera:");
    step(io, s, CameraStepPower, m->name);
    pin(io, m->reset_pin, 0, PullNone, 0);
    int rc = 0;
    for (unsigned i = 0; i < m->rails; ++i)
        if ((rc = rail_on(io, s, &m->rail[i]))) return rc;
    if (!root_set(io, module_root(m), 4, 1, 50)) return fail(s, CameraStepPower, -61, module_root(m), rd(io, CameraCc, module_root(m)));   /* 19.2 MHz */
    if ((rc = branch_on(io, s, CameraCc, module_branch(m), true))) return rc;
    pin(io, m->clock_pin, 1, PullNone, -1);
    return 0;
}
static int module_bus(const struct camera_io *io, struct camera_state *s, const struct module *m)
{
    for (unsigned k = 0; k < Cameras; ++k) if (modules[k].cci == m->cci && s->stage[k] >= ModuleKnown) return 0;     /* it runs already */
    /* 400 kHz; the maker's software talks to the large ones at 1 MHz, which would save the tele camera 0.2 s. */
    if (!qcom_cam_cci_reset_init(IO, m->cci, 1, QCOM_CAM_CCI_FAST))
        return fail(s, CameraStepBus, -60, CCI2_IRQ_STATUS_0, rd(io, m->cci, CCI2_IRQ_STATUS_0));
    return 0;
}
static int module_on(const struct camera_io *io, struct camera_state *s, const struct module *m)
{
    if (module_power(io, s, m)) return s->error;
    io->sleep(io->context, 5);
    pin(io, m->reset_pin, 0, PullNone, 1);
    io->sleep(io->context, 20);
    return module_bus(io, s, m);
}
/* The buses' lines, with the pins' strong pull-up (2.2 kOhm). */
#define STRONG (1u << 13)
static int bus_on(const struct camera_io *io, struct camera_state *s)
{
    step(io, s, CameraStepBus, "the camera's I2C");
    for (unsigned gpio = 88; gpio <= 95; ++gpio) {pin(io, gpio, 1, PullUp, -1); update(io, CameraTlmm, gpio * 0x1000u, STRONG, STRONG);}
    s->cci = rd(io, CameraCci1, 0);
    return 0;
}
static void bus_off(const struct camera_io *io)
{
    for (unsigned gpio = 88; gpio <= 95; ++gpio) {update(io, CameraTlmm, gpio * 0x1000u, STRONG, 0); pin(io, gpio, 0, PullDown, -1);}
}
/* Which of the buses' lines are high: data and clock of CCI 0's two, then of CCI 1's. All, as long as nobody talks. */
static uint32_t bus_lines(const struct camera_io *io)
{
    uint32_t high = 0;
    for (unsigned i = 0; i < 8; ++i) high |= (rd(io, CameraTlmm, (88 + i) * 0x1000u + 4) & 1) << i;
    return high;
}
/* Only the ID is read; the stabiliser (0x72) and the EEPROM (0x50 to 0x57) are left alone. */
static int identify(const struct camera_io *io, struct camera_state *s, unsigned which)
{
    const struct module *m = &modules[which];
    struct camera_found *f = &s->found[which];
    uint8_t b[2] = {0, 0};
    step(io, s, CameraStepSensor, "its ID");
    s->idle = bus_lines(io);
    f->bus = qcom_cam_cci_read_reg(IO, m->cci, m->master, m->address, m->id_register, 2, b, 2);
    if (f->bus) {
        s->stuck[0] = bus_lines(io);
        s->stuck[1] = rd(io, m->cci, CCI2_IRQ_STATUS_0);
        s->stuck[2] = rd(io, m->cci, CCI2_Q_CUR_WORD_CNT(m->master, 0));
        return -6;
    }
    f->address = m->address;
    f->id = (uint16_t)(b[0] << 8 | b[1]);
    return f->id == m->id ? 0 : -6;
}

/* ---- the ultrawide camera: four lanes of 720 Mbit/s from 19.2 MHz ---- */
#define FRAME_LINES 5224u    /* 30 pictures a second: 288 MHz / 1836 / 5224 */
static const uint32_t sensor_setup[] = {   /* register << 8 | value */
    0x304e03, 0x434816, 0x435019, 0x44080a, 0x440c0b, 0x44115f, 0x44122c, 0x462300, 0x462c0f, 0x462d00, 0x462e00, 0x468454, 0x480a07, 0x490807,
    0x490907, 0x490d0a, 0x491e0f, 0x492106, 0x492328, 0x492428, 0x492529, 0x492629, 0x49271f, 0x492820, 0x492920, 0x492a20, 0x492c05, 0x492d06,
    0x492e06, 0x492f06, 0x493003, 0x493104, 0x493204, 0x493305, 0x595e01, 0x596301, 0x303001, 0x303101, 0x304501, 0x401000, 0x401100, 0x401200,
    0x401301, 0x68a8fe, 0x68a9ff, 0x688800, 0x688900, 0x68b000, 0x305800, 0x305a00, 0x01120a, 0x01130a, 0x030301, 0x030502, 0x030600, 0x030778,
    0x030b01, 0x031000, 0x022000, 0x022201, 0x308804, 0x681302, 0x683507, 0x683601, 0x683704, 0x684d07, 0x684e01, 0x684f04,
    0x070000, 0x070110,                                 /* two by two */
    0x090001, 0x090122, 0x090200, 0x030d02, 0x011403, 0x307001, 0x010100,
};
static const struct {uint16_t at, value;} sensor_words[] = {
    {0x0344, 40}, {0x0346, 32}, {0x0348, 40 + 2 * CAMERA_WIDTH - 1}, {0x034a, 32 + 2 * CAMERA_HEIGHT - 1}, {0x034c, CAMERA_WIDTH}, {0x034e, CAMERA_HEIGHT},
    {0x0136, 0x1333}, {0x030e, 75}, {0x0820, 2880}, {0x0342, 1836}, {0x0340, FRAME_LINES}, {0x020e, 0x0100},
};
static uint32_t module_send(const struct camera_io *io, const struct module *m, uint8_t address, const uint8_t *b, unsigned n)
{
    uint32_t rc = 0;
    for (unsigned again = 0; again < 3; ++again) if (!(rc = qcom_cam_cci_write(IO, m->cci, m->master, address, b, n))) return 0;
    return rc;
}
static uint32_t sensor_send(const struct camera_io *io, const struct module *m, const uint8_t *b, unsigned n) {return module_send(io, m, m->address, b, n);}
static uint32_t sensor_write(const struct camera_io *io, const struct camera_state *s, uint16_t at, uint16_t value, unsigned bytes)
{
    const uint8_t b[4] = {(uint8_t)(at >> 8), (uint8_t)at, (uint8_t)(bytes == 2 ? value >> 8 : value), (uint8_t)value};
    return sensor_send(io, &modules[s->which], b, 2 + bytes);
}
/* The settings that came with the phone, from one place to SettingStart or the end; `from` is where to go on, and `part` how many values of the
 * list there are written. most: so many writes and no more, 0: all. 1: there is more; else 0 or an error. */
static int sensor_list(const struct camera_io *io, struct camera_state *s, uint32_t *from, uint32_t *part, unsigned most_writes)
{
    const struct module *m = &modules[s->which];
    uint32_t count = 0, at = *from, writes = 0;
    const uint16_t *list = io->settings(io->context, m->id, &count);
    if (!list) return fail(s, CameraStepSensor, -2, m->id, 0);
    while (at < count) {
        const unsigned kind = list[at] >> 12, n = list[at] & 0xfff;
        *from = at++;
        if (kind == SettingStart) break;
        if (kind == SettingPause) {io->sleep(io->context, (n + 9) / 10); continue;}
        if (kind > SettingBytes || !n || n >= count - at) return fail(s, CameraStepSensor, -22, m->id, at);
        const uint16_t reg = list[at++];
        const unsigned size = kind == SettingBytes ? 1 : 2, most = 8 / size;       /* the sensor counts on by itself */
        for (unsigned i = *part; i < n; i += most) {
            if (most_writes && writes++ == most_writes) {*part = i; return 1;}
            const unsigned values = n - i < most ? n - i : most, to = reg + i * size;
            uint8_t b[10] = {(uint8_t)(to >> 8), (uint8_t)to};
            for (unsigned k = 0; k < values; ++k) {
                const uint16_t v = list[at + i + k];
                if (size == 2) b[2 + 2 * k] = (uint8_t)(v >> 8);
                b[2 + size * k + size - 1] = (uint8_t)v;
            }
            const uint32_t rc = sensor_send(io, m, b, 2 + values * size);
            if (rc) return fail(s, CameraStepSensor, -5, to, rc);
        }
        *part = 0;
        at += n;
    }
    *from = at;
    return 0;
}
static int sensor_set(const struct camera_io *io, struct camera_state *s, unsigned most_writes)
{
    uint32_t rc;
    step(io, s, CameraStepSensor, "its settings");
    if (!modules[s->which].built_in) return sensor_list(io, s, &s->from[s->which], &s->part[s->which], most_writes);
    for (size_t i = 0; i < COUNT(sensor_setup); ++i)
        if ((rc = sensor_write(io, s, (uint16_t)(sensor_setup[i] >> 8), sensor_setup[i] & 0xff, 1))) return fail(s, CameraStepSensor, -5, sensor_setup[i] >> 8, rc);
    for (size_t i = 0; i < COUNT(sensor_words); ++i)
        if ((rc = sensor_write(io, s, sensor_words[i].at, sensor_words[i].value, 2))) return fail(s, CameraStepSensor, -5, sensor_words[i].at, rc);
    return 0;
}
/* The gain comes in when the lines of a frame are used up, 16 at most: Sony's is 1024 / (1024 - register), Samsung's register / 32. */
enum {MostExposure = (FRAME_LINES - 10) * 256};
static int sensor_expose(const struct camera_io *io, struct camera_state *s, uint32_t exposure, unsigned pattern)
{
    const struct module *m = &modules[s->which];
    exposure = exposure < 16 * 4 ? 16 * 4 : exposure > MostExposure ? MostExposure : exposure;
    const uint64_t light = (uint64_t)exposure * 6400 / m->line_ns;      /* this sensor's lines, in sixteenths */
    const uint32_t lines = light / 16 < 4 ? 4 : light / 16 < m->lines ? (uint32_t)(light / 16) : m->lines;
    uint32_t times16 = (uint32_t)(light / lines);
    times16 = times16 < 16 ? 16 : times16 > 256 ? 256 : times16;
    const uint32_t gain = m->built_in ? 1024 - 16384 / times16 : (uint32_t)(light * 2 / lines) > 512 ? 512 : (uint32_t)(light * 2 / lines) < 32 ? 32 : (uint32_t)(light * 2 / lines);
    uint32_t rc;
    s->exposure = exposure;
    s->lines = lines;
    s->gain = gain;
    if ((rc = sensor_write(io, s, 0x0202, (uint16_t)lines, 2)) || (rc = sensor_write(io, s, 0x0204, (uint16_t)gain, 2)) || (rc = sensor_write(io, s, 0x0600, (uint16_t)pattern, 2)))
        return fail(s, CameraStepSensor, -5, 0x0202, rc);
    return 0;
}

/* ---- the lens: an AW86016 on the sensor's bus drives its motor both ways from the middle. A camera whose lens does not answer goes on without. ---- */
enum {LensAddress = 0x0c, LensStep = 128};             /* a step: the most in one go, so that it does not knock against its ends */
static void lens_write(const struct camera_io *io, struct camera_state *s, const uint8_t *b, unsigned n)
{
    if (s->lens_error || !(s->lens_error = module_send(io, &modules[s->which], LensAddress, b, n))) return;
    s->lens = LensNone;
}
static void lens_go(const struct camera_io *io, struct camera_state *s, uint32_t to)
{
    const uint8_t b[3] = {3, (uint8_t)(to >> 8), (uint8_t)to};
    s->lens = to;
    lens_write(io, s, b, 3);
}
bool camera_lens(const struct camera_io *io, struct camera_state *s, uint32_t to)
{
    if (s->lens == LensNone) return true;
    if (to > LensMost) to = LensMost;
    if (s->lens != to) lens_go(io, s, to > s->lens + LensStep ? s->lens + LensStep : to + LensStep < s->lens ? s->lens - LensStep : to);
    return s->lens == to || s->lens == LensNone;
}
static void lens_on(const struct camera_io *io, struct camera_state *s)
{
    static const uint8_t first[][2] = {{2, 2}, {6, 0x40}, {7, 0x62}};      /* the maker's: against ringing */
    const struct rail *r = &modules[s->which].motor;
    s->lens = LensNone;
    s->lens_error = 0;
    if (!r->millivolts) return;
    s->lens_up = true;
    if (rail_on(io, s, r)) {s->lens_error = (uint32_t)s->error; s->error = 0; return;}
    io->sleep(io->context, 2);
    for (size_t i = 0; i < COUNT(first); ++i) {lens_write(io, s, first[i], 2); pause_us(io, 100);}
    if (!s->lens_error) lens_go(io, s, LensRest);
}
static void lens_off(const struct camera_io *io, struct camera_state *s)
{
    if (!s->lens_up) return;
    while (!camera_lens(io, s, LensRest)) io->sleep(io->context, 10);
    io->sleep(io->context, 10);
    rail_off(io, &modules[s->which].motor);
    s->lens = LensNone;
    s->lens_up = false;
}

/* ---- the PHYs: how long a pair settles before its data counts, in the timer's periods ---- */
uint8_t camera_settle(uint32_t link_hz, uint32_t timer_hz)
{
    const uint32_t bit_ps = (uint32_t)(1000000000000ull / link_hz / 2), period_ps = (uint32_t)(1000000000000ull / timer_hz);
    const uint32_t periods = (85000 + 6 * bit_ps) / period_ps;
    return periods > 6 ? (uint8_t)(periods - 6) : 0;
}
static void phy_wr(const struct camera_io *io, const struct module *m, uint32_t at, uint32_t value) {wr(io, CameraPhy, m->phy * 0x2000u + at, value);}
static void phy_pairs(const struct camera_io *io, const struct module *m)
{
    /* Per lane: first its reset values, then its settings; 0xe00 is the clock's lane, which differs in three. */
    static const uint16_t lanes[] = {0xe00, 0, 0x400, 0x800, 0xc00};
    static const uint8_t first[][2] = {{0x94, 0}, {0xa0, 0}, {0x90, 0xf}, {0x98, 8}, {0x94, 7}};
    static const uint8_t then[][2] = {{0x30, 0}, {0x00, 0x8e}, {0x38, 0xfe}, {0x2c, 1}, {0x34, 0xf}, {0x1c, 0xa}, {0x14, 0x60}, {0x3c, 0xb8}, {0x04, 0xc}, {0x20, 0}, {0x08, 0}, {0x10, 0x52}};
    for (size_t l = 0; l < COUNT(lanes); ++l) {
        for (size_t i = 0; i < COUNT(first); ++i) phy_wr(io, m, lanes[l] + first[i][0], first[i][1]);
        pause_us(io, 210);
    }
    for (size_t l = 0; l < COUNT(lanes); ++l) {
        for (size_t i = 0; i < COUNT(then); ++i) {
            uint8_t v = then[i][0] == 0x08 ? m->settle : then[i][1];
            if (!l && then[i][0] == 0x00) {
                phy_wr(io, m, 0xe28, 4);
                phy_wr(io, m, 0xe00, 0x80);
                phy_wr(io, m, 0xe0c, 0xff);
                continue;
            }
            if (!l && then[i][0] == 0x38) v = 0x1f;
            phy_wr(io, m, lanes[l] + then[i][0], v);
        }
        if (!l) continue;                /* no measuring of the lanes' skew: the sensors send no pattern for it */
        phy_wr(io, m, lanes[l] + 0x94, 0);
        for (unsigned at = 0x5c; at <= 0x64; at += 4) phy_wr(io, m, lanes[l] + at, 0);
    }
}
/* Three lanes of three wires, for 1.5 to 2 Gsymbols/s each. What the sources leave open is tried: the wiring's length, and whether the maker's
 * software counts the speed of one lane or of the link. A try without any picture makes the next start take the next set. */
enum {LinkSets = 3};
static uint8_t link_set[Cameras];
static bool no_warm;
static void phy_trios(const struct camera_io *io, const struct module *m, unsigned set)
{
    static const uint16_t lanes[] = {0x200, 0x600, 0xa00};
    static const uint8_t registers[8] = {0x68, 0x94, 0x78, 0x88, 0x6c, 0x8c, 0x70, 0x74};
    static const uint8_t rate[LinkSets][8] = {{0xf1, 1, 0x2e, 0x20, 0x05, 0x37, 0, 3}, {0xf1, 1, 0x2e, 0x20, 0x3d, 0x30, 0, 3}, {0x41, 1, 0x81, 0x20, 0x3f, 0x37, 0, 0}};
    static const uint8_t first[][2] = {{0xf4, 0}, {0xf8, 0}, {0xfc, 0}, {0xf0, 0xef}};
    static const uint8_t then[][2] = {{0x04, 0}, {0xe4, 0}, {0xe8, 0x7f}, {0xec, 0x7f}, {0x18, 0x3e}, {0x1c, 0x41}, {0x20, 0x41}, {0x24, 0x7f}, {0x28, 0}, {0x2c, 0}, {0x64, 1},
        {0x44, 0xb2}, {0xbc, 0xd0}, {0x54, 0}, {0x40, 0}, {0x60, 0xa8}, {0x84, 0}, {0x90, 2}};
    for (size_t l = 0; l < COUNT(lanes); ++l) for (size_t i = 0; i < COUNT(registers); ++i) phy_wr(io, m, lanes[l] + registers[i], rate[set][i]);
    pause_us(io, 10);
    for (size_t l = 0; l < COUNT(lanes); ++l) {
        phy_wr(io, m, lanes[l] + 0x0c, m->settle);
        phy_wr(io, m, lanes[l] + 0x08, 0);
        phy_wr(io, m, lanes[l] + 0x10, 0);
        phy_wr(io, m, lanes[l] + 0x14, set < 2 && m->settle < 26 ? 9 : 0);     /* the slower one of the two */
    }
    for (size_t l = 0; l < COUNT(lanes); ++l) {
        for (size_t i = 0; i < COUNT(first); ++i) phy_wr(io, m, lanes[l] + first[i][0], first[i][1]);
        pause_us(io, 211);
    }
    for (size_t l = 0; l < COUNT(lanes); ++l) {
        for (size_t i = 0; i < COUNT(then); ++i) phy_wr(io, m, lanes[l] + then[i][0], then[i][1]);
        phy_wr(io, m, lanes[l] + 0x110, 0x35);
    }
}
static void phy_on(const struct camera_io *io, const struct module *m, unsigned set)
{
    phy_wr(io, m, 0x1000, 1);
    pause_us(io, 100);
    phy_wr(io, m, 0x1014, m->trios ? 0x2a : 0xd5);    /* all lanes, for pairs also the clock's */
    phy_wr(io, m, 0x1084, 0);
    phy_wr(io, m, 0x108c, 0);
    pause_us(io, 1);
    phy_wr(io, m, 0x101c, 0x7a);
    phy_wr(io, m, 0x1018, 1);
    if (m->trios) phy_trios(io, m, set); else phy_pairs(io, m);
    phy_wr(io, m, 0x1000, m->trios ? 0xe : 2);
    if (m->trios) pause_us(io, 3050);
}
static void phy_off(const struct camera_io *io, const struct module *m)
{
    phy_wr(io, m, 0x1014, 0);
    phy_wr(io, m, 0x1000, 1);
}

/* ---- the receiver (CSID 0) and the writer (TFE 0, from 0x1800; its memory side from 0x3000), raw path 0, which is the writer's client 7 ---- */
enum {Client = 0x3900, FrameDone = 1u << 13, WriterBad = 0xd0000000u};
static void receiver_clear(const struct camera_io *io, struct camera_state *s)
{
    const uint32_t top = rd(io, CameraIsp, 0x70), rx = rd(io, CameraIsp, 0x20), path = rd(io, CameraIsp, 0x40);
    s->receiver |= rx;
    s->path |= path;
    wr(io, CameraIsp, 0x28, rx);
    wr(io, CameraIsp, 0x48, path);
    wr(io, CameraIsp, 0x78, top);
    wr(io, CameraIsp, 0x80, 1);
}
/* The writer takes one frame for each address it is given, and then nothing until the next. */
void camera_ask(const struct camera_io *io, struct camera_state *s, unsigned slot)
{
    wr(io, CameraIsp, Client + 0x04, s->iova + slot * CAMERA_STEP);
    wr(io, CameraIsp, 0x182c, 2);
    ++s->asked;
}
static int receiver_on(const struct camera_io *io, struct camera_state *s)
{
    const struct module *m = &modules[s->which];
    step(io, s, CameraStepReceiver, "the receiver and the writer");
    s->csid = rd(io, CameraIsp, 0);
    s->tfe = rd(io, CameraIsp, 0x1800);
    wr(io, CameraIsp, 0x74, 1);
    wr(io, CameraIsp, 0x78, 1);
    wr(io, CameraIsp, 0x80, 1);
    wr(io, CameraIsp, 0x10, 0x1e);
    if (!until(io, CameraIsp, 0x70, 1, 1)) return fail(s, CameraStepReceiver, -60, 0x70, s->csid);
    receiver_clear(io, s);
    s->receiver = s->path = 0;
    wr(io, CameraIsp, 0x1834, 1);
    wr(io, CameraIsp, 0x1814, 1);
    if (!until(io, CameraIsp, 0x184c, 1, 1)) return fail(s, CameraStepReceiver, -60, 0x184c, s->tfe);
    wr(io, CameraIsp, 0x1840, 1);
    wr(io, CameraIsp, 0x1830, 1);

    /* The way to the memory: how urgent the writer's requests are. */
    static const struct {uint16_t at; uint32_t value;} urgency[] = {{0x8c30, 0x55554433}, {0x8c34, 0x66555555}, {0x8c38, 0x1030}, {0x8c40, 0xffffff00}, {0x8c48, 0xf}};
    for (size_t i = 0; i < COUNT(urgency); ++i) wr(io, CameraNoc, urgency[i].at, urgency[i].value);

    /* A whole frame as it comes, in units of 16 bytes. What it may write to ends with the buffer: the SMMU has nothing behind it. */
    wr(io, CameraIsp, Client + 0x0c, 0xffff);
    wr(io, CameraIsp, Client + 0x10, 0);
    wr(io, CameraIsp, Client + 0x14, 0xffff);
    wr(io, CameraIsp, Client + 0x08, frame_bytes(m));
    wr(io, CameraIsp, Client + 0x18, 0);
    wr(io, CameraIsp, Client + 0x38, 0);
    wr(io, CameraIsp, Client + 0x3c, 1);
    wr(io, CameraIsp, Client + 0x30, 0);
    wr(io, CameraIsp, Client + 0x34, 1);
    wr(io, CameraIsp, 0x1834, 3);
    wr(io, CameraIsp, 0x3018, WriterBad | 0xff0f);
    wr(io, CameraIsp, Client, 1u << 16 | 1);
    wr(io, CameraIsp, 0x1e60, 1);
    wr(io, CameraIsp, 0x1e70, 0x00140014);
    camera_ask(io, s, 0);

    /* The lanes, in order, and whose. */
    wr(io, CameraIsp, 0x100, (m->trios ? 2 | 0x210u << 4 | 1u << 24 : 3 | 0x3210u << 4) | (m->phy + 1u) << 20);
    wr(io, CameraIsp, 0x104, 1);                                  /* corrects single bits */
    wr(io, CameraIsp, 0x24, 0x09ffb800);
    wr(io, CameraIsp, 0x300, 0x2bu << 16 | 0xfu << 12 | 1u << 2 | 1);   /* RAW10 as it comes, measured */
    wr(io, CameraIsp, 0x304, 2);
    wr(io, CameraIsp, 0x3b0, 9);
    wr(io, CameraIsp, 0x44, 0x3ffff & ~(3u << 10));               /* not one for every line */
    update(io, CameraIsp, 0x300, OFF, OFF);
    wr(io, CameraIsp, 0x308, 1);                                  /* from the next frame on */
    return 0;
}
static void receiver_off(const struct camera_io *io)
{
    wr(io, CameraIsp, Client, 0);
    wr(io, CameraIsp, 0x182c, 2);
    wr(io, CameraIsp, 0x3018, 0);
    wr(io, CameraIsp, 0x1834, 1);
    wr(io, CameraIsp, 0x1840, 1);
    wr(io, CameraIsp, 0x1830, 1);
    wr(io, CameraIsp, 0x1814, 1);
    until(io, CameraIsp, 0x184c, 1, 1);
    wr(io, CameraIsp, 0x1834, 0);
    wr(io, CameraIsp, 0x10, 0x1e);
    io->sleep(io->context, 1);
    wr(io, CameraIsp, 0x74, 0);
}
/* What the receiver and the writer have noted since. */
static void look(const struct camera_io *io, struct camera_state *s)
{
    ++s->polls;
    receiver_clear(io, s);
    const uint32_t top = rd(io, CameraIsp, 0x184c), bus = rd(io, CameraIsp, 0x3028);
    wr(io, CameraIsp, 0x3020, bus);
    wr(io, CameraIsp, 0x3030, 1);
    wr(io, CameraIsp, 0x1840, top);
    wr(io, CameraIsp, 0x1830, 1);
    s->top |= top;
    s->writer |= bus;
    s->violation |= rd(io, CameraIsp, 0x1870) | rd(io, CameraIsp, 0x3064);
    const uint32_t over = rd(io, CameraIsp, 0x3068);
    if (over) {s->overflow |= over; wr(io, CameraIsp, 0x3060, over);}
    s->size |= rd(io, CameraIsp, 0x3070);
    s->packets = rd(io, CameraIsp, 0x160);
    s->ecc = rd(io, CameraIsp, 0x164);
    s->crc = rd(io, CameraIsp, 0x168);
    if (rd(io, CameraIsp, 0x378)) s->measured = rd(io, CameraIsp, 0x378);
    s->fault = io->fault(io->context);
    if (bus & FrameDone) ++s->frames;
}
int camera_look(const struct camera_io *io, struct camera_state *s)
{
    if (s->frames >= s->asked) return 1;
    look(io, s);
    if (s->fault) return fail(s, CameraStepStream, -14, s->fault, s->frames);
    if (s->frames >= s->asked) {s->waited = 0; return 1;}
    if (++s->waited <= 500) return 0;
    static const uint16_t states[9] = {0x10b0, 0x10b4, 0x10b8, 0x10bc, 0xec0, 0x0c0, 0x4c0, 0x8c0, 0xcc0};
    static const uint16_t trios[9] = {0x10b0, 0x10b4, 0x10b8, 0x10bc, 0x358, 0x758, 0xb58, 0x340, 0x740};
    const struct module *m = &modules[s->which];
    for (unsigned i = 0; i < 9; ++i) s->phy[i] = rd(io, CameraPhy, m->phy * 0x2000u + (m->trios ? trios : states)[i]);
    uint8_t b[2] = {0xee, 0xee};
    qcom_cam_cci_read_reg(IO, m->cci, m->master, m->address, 0x0005, 2, b, 1);
    qcom_cam_cci_read_reg(IO, m->cci, m->master, m->address, 0x0100, 2, b + 1, 1);
    s->alive = (uint32_t)b[0] << 8 | b[1];
    if (!s->frames && s->warm) no_warm = true;       /* it may be the short way that does not work: from now on always from the start */
    else if (!s->frames) ++link_set[s->which];
    return fail(s, CameraStepStream, -60, s->receiver, s->path);
}
/* A picture: the fourth frame from now, so that a change of the exposure is in it. Nobody writes to it afterwards. */
static const uint8_t *picture(const struct camera_io *io, struct camera_state *s)
{
    for (unsigned i = 0; i < 5; ++i) {
        int there;
        while (!(there = camera_look(io, s))) io->sleep(io->context, 1);
        if (there < 0) return NULL;
        if (i < 4) camera_ask(io, s, 0);
    }
    const uint8_t *raw = io->picture(io->context, 0);
    if (!raw) fail(s, CameraStepPicture, -12, 0, 0);
    return raw;
}

/* ---- the picture: red, green / green, blue ---- */
static uint32_t pixel(const uint8_t *line, uint32_t x) {line += x / 4 * 5; return (uint32_t)line[x % 4] << 2 | (line[4] >> x % 4 * 2 & 3);}
void camera_shrink(const uint8_t *raw, uint16_t small[CAMERA_ROWS][CAMERA_COLUMNS][3], uint32_t mean[3])
{
    uint64_t all[3] = {0, 0, 0};
    for (uint32_t row = 0; row < CAMERA_ROWS; ++row) for (uint32_t column = 0; column < CAMERA_COLUMNS; ++column) {
        uint32_t sum[3] = {0, 0, 0};
        for (uint32_t y = row * 40; y < row * 40 + 40; y += 2) {
            const uint8_t *a = raw + y * CAMERA_LINE, *b = a + CAMERA_LINE;
            for (uint32_t x = column * 40; x < column * 40 + 40; x += 2) {
                sum[0] += pixel(a, x);
                sum[1] += pixel(a, x + 1) + pixel(b, x);
                sum[2] += pixel(b, x + 1);
            }
        }
        for (unsigned c = 0; c < 3; ++c) {
            small[row][column][c] = (uint16_t)(sum[c] / (c == 1 ? 800 : 400));
            all[c] += small[row][column][c];
        }
    }
    for (unsigned c = 0; c < 3; ++c) mean[c] = (uint32_t)(all[c] / (CAMERA_ROWS * CAMERA_COLUMNS));
}
static bool judge_bars(struct camera_state *s)
{
    static const char names[] = "KRGYBMCW", right[] = "WYCGMRBK";    /* red 1, green 2, blue 4 */
    for (unsigned bar = 0; bar < 8; ++bar) {
        const uint16_t *cell = s->small[CAMERA_ROWS / 2][bar * CAMERA_COLUMNS / 8 + 2];
        s->bars[bar] = names[(cell[0] > 512) | (cell[1] > 512) << 1 | (cell[2] > 512) << 2];
    }
    s->bars[8] = 0;
    return !memcmp(s->bars, right, 8);
}
/* The large sensors send four to five times as much as the ultrawide one: the receiver at 400 instead of 300 MHz, the writer's part at 570
 * instead of 350. */
static bool stream_clocks(const struct camera_io *io, bool fast)
{
    const bool parked = root_set(io, 0x1c004, 0, 1, 0);
    pll_off(io, Pll4, true);
    return parked && pll_on(io, Pll4, fast ? pll4_fast : pll4, COUNT(pll4), true) && root_set(io, 0x1c004, 2, 1, 0) && root_set(io, 0x1c030, 6, fast ? 2 : 3, 0);
}
static int stream_on(const struct camera_io *io, struct camera_state *s, unsigned pattern, uint32_t exposure)
{
    const struct module *m = &modules[s->which];
    step(io, s, CameraStepMemory, "memory for pictures");
    int rc = io->memory(io->context, frame_bytes(m), &s->iova);
    if (rc) return fail(s, CameraStepMemory, rc, 0, 0);
    if (s->stage[s->which] != ModuleReady && (rc = sensor_set(io, s, 0))) return rc;
    if ((rc = sensor_expose(io, s, exposure, pattern))) return rc;
    if (!m->built_in && !stream_clocks(io, true)) return fail(s, CameraStepClocks, -60, Pll4, rd(io, CameraCc, Pll4));
    for (size_t i = 0; i < COUNT(stream_branches); ++i)
        if ((rc = branch_on(io, s, CameraCc, stream_branches[i].at, stream_branches[i].essential))) return rc;
    for (unsigned i = 0; i < 2; ++i) if ((rc = branch_on(io, s, CameraCc, phy_branch(m, i), true))) return rc;
    if ((rc = receiver_on(io, s))) return rc;
    s->streaming = true;
    s->link = link_set[s->which] % LinkSets;
    phy_on(io, m, s->link);
    step(io, s, CameraStepStream, "pictures");
    uint32_t from = s->from[s->which], part = 0;
    if (!m->built_in) return sensor_list(io, s, &from, &part, 0);
    const uint32_t bus = sensor_write(io, s, 0x0100, 1, 1);
    return bus ? fail(s, CameraStepStream, -5, 0x0100, bus) : 0;
}
static void stream_off(const struct camera_io *io, struct camera_state *s)
{
    const struct module *m = &modules[s->which];
    if (s->streaming) {
        wr(io, CameraIsp, 0x308, 0);          /* both stop with the end of the frame */
        sensor_write(io, s, 0x0100, 0, 1);
        io->sleep(io->context, 40);
        receiver_off(io);
        phy_off(io, m);
        s->streaming = false;
    }
    for (unsigned i = 0; i < 2; ++i) update(io, CameraCc, phy_branch(m, i), 1, 0);
    for (size_t i = COUNT(stream_branches); i--;) update(io, CameraCc, stream_branches[i].at, 1, 0);
    if (!m->built_in) stream_clocks(io, false);
}
static void stream(const struct camera_io *io, struct camera_state *s)
{
    const uint8_t *raw = stream_on(io, s, 2, 1000 * 16) ? NULL : picture(io, s);
    if (raw) {
        step(io, s, CameraStepBars, "the test picture's bars");
        camera_shrink(raw, s->small, s->mean);
        s->has_picture = true;
        if (!judge_bars(s)) fail(s, CameraStepBars, -74, 0, 0);
    }
    /* A real picture; not when the bars' colours are in another order. */
    if (raw && s->level >= CameraPicture && !s->error) {
        step(io, s, CameraStepPicture, "a picture");
        uint32_t exposure = 1000 * 16;
        for (unsigned turn = 0; turn < 6; ++turn) {
            if (sensor_expose(io, s, exposure, 0) || !(raw = picture(io, s))) break;
            camera_shrink(raw, s->small, s->mean);
            const uint32_t light = s->mean[1] > 64 ? s->mean[1] - 64 : 1;    /* 64: black */
            if (light > 120 && light < 300) break;
            const uint64_t next = (uint64_t)s->exposure * 200 / light, most = (uint64_t)s->exposure * 8;
            exposure = (uint32_t)(next > most ? most : next);
            if (exposure < 16 * 4) exposure = 16 * 4;
            if (exposure > MostExposure) exposure = MostExposure;
            if (exposure == s->exposure) break;
        }
    }
    stream_off(io, s);
}

static void survey(const struct camera_io *io, struct camera_state *s)
{
    static const uint8_t gpios[8] = {42, 43, 85, 86, 92, 93, 94, 95};
    step(io, s, CameraStepSurvey, "survey");
    s->gcc[0] = rd(io, CameraGcc, CameraReset);
    for (size_t i = 0; i < COUNT(gcc_camera); ++i) s->gcc[1 + i] = rd(io, CameraGcc, gcc_camera[i]);
    for (size_t i = 0; i < COUNT(gpios); ++i) {
        s->pins[i] = rd(io, CameraTlmm, gpios[i] * 0x1000u);
        s->levels |= (rd(io, CameraTlmm, gpios[i] * 0x1000u + 4) & 1) << i;
    }
    for (unsigned i = 0; i < 4; ++i) s->bus[i] = rd(io, CameraTlmm, (BusData + i / 2) * 0x1000u + i % 2 * 4);
    /* Without their clock the camera's registers do not answer, and reading them stops the phone. */
    if (s->gcc[1] & 1 && !(s->gcc[1] & OFF)) s->gdsc = rd(io, CameraCc, Domain);
}
/* Power and clocks for all cameras, and their I2C. */
static int system_on(const struct camera_io *io, struct camera_state *s)
{
    s->clocks_up = true;
    if (clocks_on(io, s) || bus_on(io, s)) return s->error;
    s->bus_up = true;
    return 0;
}
static void system_off(const struct camera_io *io, struct camera_state *s)
{
    if (io->closing) io->closing(io->context);
    if (s->bus_up) bus_off(io);
    if (s->clocks_up) clocks_off(io, s);
    supplies_off(io, s);
    s->bus_up = s->clocks_up = false;
}
/* The image processor, and the two blocks its firmware works with (BPS, IPE). Seen on the phone: without the timer (the first branch) the
 * firmware's start stopped the phone, probably for that reason; before the clocks of both blocks were on, the firmware hung at the first message. */
static const struct root processor_roots[] = {{0x20014, 1, 5}, {0x1a004, 6, 3}, {0x1b004, 6, 3}};      /* 400 MHz, 300, 300 */
static const uint32_t processor_branches[] = {0x20038, 0x1a064, 0x1a048, 0x1a01c, 0x1b034, 0x1b030, 0x1b01c, 0x2002c};
int camera_processor_join(const struct camera_io *io, struct camera_state *s)
{
    memset(s, 0, sizeof *s);
    for (size_t i = 0; i < COUNT(processor_roots); ++i) {
        const struct root *r = &processor_roots[i];
        if (!root_set(io, r->at, r->source, r->divider, 0)) return fail(s, CameraStepClocks, -61, r->at, rd(io, CameraCc, r->at));
    }
    int rc = 0;
    for (size_t i = 0; !rc && i < COUNT(processor_branches); ++i) rc = branch_on(io, s, CameraCc, processor_branches[i], true);
    return rc;
}
int camera_processor_on(const struct camera_io *io, struct camera_state *s)
{
    struct camera_state joined;
    memset(s, 0, sizeof *s);
    for (size_t i = 0; i < COUNT(gcc_camera); ++i) s->gcc[1 + i] = rd(io, CameraGcc, gcc_camera[i]);
    s->clocks_up = true;
    if (clocks_on(io, s)) return s->error;
    if (camera_processor_join(io, &joined)) return fail(s, CameraStepClocks, joined.error, joined.at, joined.value);
    return 0;
}
void camera_processor_leave(const struct camera_io *io)
{
    for (size_t i = COUNT(processor_branches); i--;) update(io, CameraCc, processor_branches[i], 1, 0);
    for (size_t i = COUNT(processor_roots); i--;) root_set(io, processor_roots[i].at, 0, 1, 0);
}
bool camera_processor_speed(const struct camera_io *io, bool fast)
{
    const bool bps = root_set(io, 0x1a004, 6, fast ? 1 : 3, 0), ipe = root_set(io, 0x1b004, 6, fast ? 1 : 3, 0);
    return bps && ipe;
}
void camera_processor_off(const struct camera_io *io, struct camera_state *s)
{
    if (!s->clocks_up) return;
    if (!(rd(io, CameraGcc, gcc_camera[0]) & OFF)) camera_processor_leave(io);
    clocks_off(io, s);
    s->clocks_up = false;
}
int camera_run(const struct camera_io *io, struct camera_state *s, int level)
{
    memset(s, 0, sizeof *s);
    s->level = level;
    survey(io, s);
    if (level >= CameraSupplies) {
        if (!supplies(io, s) && level >= CameraIdentify && !system_on(io, s)) {
            /* All, whatever becomes of the first. The ultrawide camera last, for it stays on for the pictures. */
            for (unsigned which = Cameras; which--;) {
                const struct module *m = &modules[which];
                if (which && level > CameraIdentify) continue;
                s->which = which;
                const int missing = module_on(io, s, m) ? 0 : identify(io, s, which);
                if (missing && !which) fail(s, CameraStepSensor, missing, s->found[0].address, s->found[0].id);
                if (which && s->error) {s->found[which].bus = s->value; s->error = 0;}      /* the rows say it; the others go on */
                if (!s->error && !which && level >= CameraBars) stream(io, s);
                module_off(io, s, m);
            }
        }
        system_off(io, s);
    }
    if (!s->error) s->step = CameraStepDone;
    return s->error;
}
/* One stage further with the camera s->which. wait: with the pauses between the stages, and to the end of the settings; else the caller has waited. */
static int module_next(const struct camera_io *io, struct camera_state *s, bool wait)
{
    const uint32_t which = s->which;
    const struct module *m = &modules[which];
    int rc = 0;
    switch (s->stage[which]) {
    case ModuleOff:
        s->stage[which] = ModulePowered;              /* before it is: what is on has to go off again */
        s->from[which] = s->part[which] = 0;
        return module_power(io, s, m);
    case ModulePowered:
        if (wait) io->sleep(io->context, 5);
        pin(io, m->reset_pin, 0, PullNone, 1);
        s->stage[which] = ModuleReleased;
        return 0;
    case ModuleReleased:
        if (wait) io->sleep(io->context, 20);
        if (module_bus(io, s, m)) return s->error;
        if ((rc = identify(io, s, which))) return fail(s, CameraStepSensor, rc, s->found[which].bus, s->found[which].id);
        s->stage[which] = ModuleKnown;
        return 0;
    case ModuleKnown:
        if (!(rc = sensor_set(io, s, wait ? 0 : 48))) s->stage[which] = ModuleReady;
        return s->error;
    default: return 0;
    }
}
static void module_drop(const struct camera_io *io, struct camera_state *s, unsigned which)
{
    if (!s->stage[which]) return;
    s->stage[which] = ModuleOff;
    module_off(io, s, &modules[which]);
}
/* The lens in use and the parked one change places. */
static void lens_exchange(struct camera_state *s)
{
    const struct camera_parked used = {s->which, s->lens, s->lens_error, s->lens_up};
    s->which = s->parked.which;
    s->lens = s->parked.lens;
    s->lens_error = s->parked.error;
    s->lens_up = s->parked.up;
    s->parked = used;
}
static void lens_parked(const struct camera_io *io, struct camera_state *s)      /* now */
{
    if (!s->parked.up) return;
    lens_exchange(s);
    lens_off(io, s);
    lens_exchange(s);
}
void camera_rest(const struct camera_io *io, struct camera_state *s)
{
    if (!s->module_up) return;
    stream_off(io, s);
    lens_parked(io, s);
    if (s->lens_up) {
        s->parked = (struct camera_parked){s->which, s->lens, s->lens_error, true};
        s->lens = LensNone;
        s->lens_up = false;
    }
    s->module_up = false;
    if (no_warm) {lens_parked(io, s); module_drop(io, s, s->which);}
}
int camera_open(const struct camera_io *io, struct camera_state *s, unsigned which, uint32_t exposure)
{
    if (which >= Cameras) return -22;
    if (s->bus_up && !s->error) {
        camera_rest(io, s);
        /* From the state, not from the member: the kernel stops when more is cleared than the member named has room for. */
        memset((uint8_t *)s + offsetof(struct camera_state, csid), 0, offsetof(struct camera_state, iova) - offsetof(struct camera_state, csid));
        s->waited = 0;
    } else {
        memset(s, 0, sizeof *s);
        s->level = CameraService;
        survey(io, s);
        if (!supplies(io, s)) system_on(io, s);
    }
    if (!s->error) {
        if (s->parked.up && s->parked.which == which) lens_parked(io, s);
        s->module_up = true;
        s->which = which;
        s->warm = s->stage[which] == ModuleReady;
        while (!s->error && s->stage[which] != ModuleReady) module_next(io, s, true);
        if (!s->error) {lens_on(io, s); stream_on(io, s, 0, exposure ? exposure : 1000 * 16);}
    }
    if (s->error) camera_close(io, s);
    return s->error;
}
bool camera_idle(const struct camera_io *io, struct camera_state *s)
{
    if (s->parked.up) {
        lens_exchange(s);
        if (s->lens == LensRest || s->lens == LensNone) lens_off(io, s); else camera_lens(io, s, LensRest);
        lens_exchange(s);
        return true;
    }
    if (!s->streaming || no_warm || s->which == CameraFront) return false;
    static const uint8_t rear[] = {CameraTele, CameraMain, CameraUltrawide};
    for (unsigned i = 0; i < COUNT(rear); ++i) {
        const unsigned which = rear[i];
        if (s->stage[which] == ModuleReady || s->given_up[which]) continue;
        const uint32_t used = s->which, at = s->at, value = s->value;
        const int32_t reached = s->step;
        s->which = which;
        if (module_next(io, s, false)) {              /* the one in use goes on without it */
            s->error = 0;
            s->at = at;
            s->value = value;
            s->given_up[which] = 1;
            module_drop(io, s, which);
        }
        s->which = used;
        s->step = reached;
        return true;
    }
    return false;
}
int camera_expose(const struct camera_io *io, struct camera_state *s, uint32_t exposure) {return sensor_expose(io, s, exposure, 0);}
void camera_close(const struct camera_io *io, struct camera_state *s)
{
    camera_rest(io, s);
    lens_parked(io, s);
    for (unsigned which = 0; which < Cameras; ++which) module_drop(io, s, which);
    system_off(io, s);
}

int camera_row(const struct camera_state *s, unsigned index, char *out, size_t cap)
{
    if (!s->level) return 0;
    switch (index) {
    case 0:
        return snprintf(out, cap, "[camera] %d st=%d err=%d at %x: %x | gcc %x %x %x %x %x %x gdsc %x stopped %x | chips %02x%02x on %02x %d, %02x%02x on %02x %d | i2c %x "
                        "wide %02x: %04x (%x) tele %02x: %04x (%x)", s->level, s->step, s->error, s->at, s->value, s->gcc[0], s->gcc[1], s->gcc[2], s->gcc[3], s->gcc[4], s->gcc[5],
                        s->gdsc, s->stopped, s->chip[0][0], s->chip[0][1], s->chip[0][2], s->chip[0][3], s->chip[1][0], s->chip[1][1], s->chip[1][2], s->chip[1][3], s->cci,
                        s->found[0].address, s->found[0].id, s->found[0].bus, s->found[1].address, s->found[1].id, s->found[1].bus);
    case 1:
        return snprintf(out, cap, "[camera] use %u link %u ready %u%u%u%u, main %02x: %04x (%x) front %02x: %04x (%x) | pins %x %x %x %x %x %x %x %x bus %x:%x %x:%x levels %x | lines %x, then %x irq %x words %x", s->which, s->link,
                        s->stage[0], s->stage[1], s->stage[2], s->stage[3],
                        s->found[2].address, s->found[2].id, s->found[2].bus, s->found[3].address, s->found[3].id, s->found[3].bus, s->pins[0], s->pins[1], s->pins[2], s->pins[3], s->pins[4], s->pins[5], s->pins[6], s->pins[7], s->bus[0], s->bus[1], s->bus[2], s->bus[3], s->levels, s->idle, s->stuck[0], s->stuck[1], s->stuck[2]);
    case 2:
        return snprintf(out, cap, "[camera] csid %x tfe %x frames %u polls %u | rx %x path %x top %x writer %x viol %x over %x size %x fault %x | packets %u ecc %u crc %u "
                        "measured %x phy %x %x %x %x, %x %x %x %x %x sensor %x | lines %u gain %u lens %x (%x) mean %u %u %u bars %s", s->csid, s->tfe, s->frames, s->polls, s->receiver, s->path, s->top, s->writer, s->violation,
                        s->overflow, s->size, s->fault, s->packets, s->ecc, s->crc, s->measured, s->phy[0], s->phy[1], s->phy[2], s->phy[3], s->phy[4], s->phy[5], s->phy[6], s->phy[7], s->phy[8], s->alive, s->lines, s->gain, s->lens, s->lens_error,
                        s->mean[0], s->mean[1], s->mean[2], s->bars[0] ? s->bars : "none");
    default: break;
    }
    index -= 3;
    if (!s->has_picture || index >= CAMERA_ROWS || cap < 32 + CAMERA_COLUMNS * 3) return 0;
    int at = snprintf(out, cap, "[camera] picture %02u ", index);
    for (unsigned x = 0; x < CAMERA_COLUMNS; ++x) for (unsigned c = 0; c < 3; ++c) {
        uint32_t root = 0;                      /* 0 to 63: the square root of four times the value */
        while ((root + 1) * (root + 1) <= 4u * s->small[index][x][c]) ++root;
        out[at++] = (char)('0' + root);
    }
    out[at] = 0;
    return at;
}
