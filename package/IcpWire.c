/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See IcpWire.h. */
#include "IcpWire.h"
#include <string.h>

static void order(void)     /* between what the firmware wrote and what we read of it, and the other way round */
{
#if defined(__aarch64__)
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}
static uint32_t get(const struct icp_io *io, uint32_t at) {return io->memory[at / 4];}
static void set(const struct icp_io *io, uint32_t at, uint32_t value) {io->memory[at / 4] = value;}
static const uint32_t ring_at[IcpRings] = {IcpAtCommand, IcpAtMessage, IcpAtLog}, ring_words[IcpRings] = {IcpCommandWords, IcpMessageWords, IcpLogWords};

void icp_prepare(const struct icp_io *io)
{
    const uint32_t table[6] = {0xffffffff, IcpTableSize, IcpTableHeader, IcpRingHeader, IcpRings, IcpRings};
    for (unsigned i = 0; i < 6; ++i) set(io, IcpAtTable + 4 * i, table[i]);
    for (unsigned ring = 0; ring < IcpRings; ++ring) {
        set(io, ICP_FIELD(ring, IcpRingActive), 1);
        set(io, ICP_FIELD(ring, IcpRingStart), ICP_UNCACHED + ring_at[ring]);
        set(io, ICP_FIELD(ring, IcpRingType), ring);              /* an interrupt for every packet */
        set(io, ICP_FIELD(ring, IcpRingWords), ring_words[ring]);
        set(io, ICP_FIELD(ring, IcpRingRxMark), 1);
        set(io, ICP_FIELD(ring, IcpRingTxMark), ring == IcpRingLog ? 1024 : 1);
        set(io, ICP_FIELD(ring, IcpRingRxAsk), ring != IcpRingLog);
    }
    set(io, IcpAtCrash, IcpCrashSize);
}

static bool gate_is(volatile uint32_t *at, uint32_t mask, uint32_t value, void (*sleep)(void *, unsigned))
{
    for (unsigned waited = 0; waited < 20; ++waited) {
        if ((at[IcpGateStatus / 4] & mask) == value) return true;
        sleep(NULL, 1);
    }
    return false;
}
int icp_gate(volatile uint32_t *at, bool open, void (*sleep)(void *context, unsigned ms), uint32_t *status)
{
    *status = at[IcpGateStatus / 4] & 0xffff;
    bool done;
    if (open) {
        done = gate_is(at, IcpGateOpen, IcpGateOpen, sleep);                       /* it may open by itself */
        if (!done) {
            at[IcpGateControl / 4] = 1;
            done = gate_is(at, IcpGateOpen, IcpGateOpen, sleep);
        }
    } else {
        at[IcpGateControl / 4] = 0;
        done = gate_is(at, IcpGateOpen | IcpGateRefuses, 0, sleep);
    }
    *status |= at[IcpGateStatus / 4] << 16;
    return done ? 0 : -60;
}

int icp_send(const struct icp_io *io, const uint32_t *packet)
{
    const uint32_t words = packet[0] / 4, read = get(io, ICP_FIELD(IcpRingCommand, IcpRingRead));
    uint32_t write = get(io, ICP_FIELD(IcpRingCommand, IcpRingWrite));
    if (words < 2 || read >= IcpCommandWords || write >= IcpCommandWords) return -22;
    const uint32_t space = write >= read ? IcpCommandWords - (write - read) : read - write;
    if (space <= words) return -55;
    for (uint32_t i = 0; i < words; ++i) {
        set(io, IcpAtCommand + 4 * write, packet[i]);
        write = (write + 1) % IcpCommandWords;
    }
    order();
    set(io, ICP_FIELD(IcpRingCommand, IcpRingWrite), write);
    io->write(io->context, IcpIrq, IcpDoorbell, 1);
    return 0;
}
/* The other side is a program on another processor: nothing it says about sizes and places is taken on trust. */
int icp_receive(const struct icp_io *io, unsigned ring, uint32_t *packet, uint32_t cap)
{
    const uint32_t all = ring_words[ring], write = get(io, ICP_FIELD(ring, IcpRingWrite));
    uint32_t read = get(io, ICP_FIELD(ring, IcpRingRead));
    if (read >= all || write >= all) return -22;
    if (read == write) return 0;
    order();
    const uint32_t there = write > read ? write - read : all - read + write, bytes = get(io, ring_at[ring] + 4 * read), words = bytes / 4;
    if (bytes & 3 || words < 2 || words > there) {
        set(io, ICP_FIELD(ring, IcpRingRead), write);            /* where the next packet starts is not known any more */
        return -71;
    }
    for (uint32_t i = 0; i < words; ++i) {
        if (i < cap) packet[i] = get(io, ring_at[ring] + 4 * read);
        read = (read + 1) % all;
    }
    order();
    set(io, ICP_FIELD(ring, IcpRingRead), read);
    return (int)(words < cap ? words : cap);
}

int icp_fail(const struct icp_io *io, struct icp_state *s, int error)
{
    s->error = error;
    s->fault = io->read(io->context, IcpIrq, IcpFault);
    s->taken = get(io, ICP_FIELD(IcpRingCommand, IcpRingRead));
    for (unsigned i = 0; i < IcpGps; ++i) s->gp[i] = io->read(io->context, IcpCsr, ICP_GP(i));
    order();
    for (unsigned i = 0; i + 1 < sizeof s->crash; ++i) {
        const char c = (char)(get(io, IcpAtCrash + 4 + (i & ~3u)) >> 8 * (i & 3));
        if (!c) break;
        s->crash[i] = c < ' ' || c > '~' ? ' ' : c;
    }
    return error;
}
static void step(const struct icp_io *io, struct icp_state *s, int number, const char *name)
{
    s->step = number;
    io->say(io->context, name);
}
/* The firmware's log: size, type, kind, length, time (2), text. */
static void read_log(const struct icp_io *io, struct icp_state *s)
{
    uint32_t packet[64];
    int words;
    for (unsigned n = 0; n < 64 && (words = icp_receive(io, IcpRingLog, packet, 64)); ++n) {
        if (words < 7 || packet[1] != IcpMsgLog) continue;
        char text[160];
        uint32_t length = ((uint32_t)words - 6) * 4;
        if (length > packet[3]) length = packet[3];
        if (length > sizeof text - 1) length = sizeof text - 1;
        uint32_t at = 0;
        for (; at < length; ++at) {
            const char c = (char)(packet[6 + at / 4] >> 8 * (at & 3));
            if (!c) break;
            text[at] = c < ' ' || c > '~' ? ' ' : c;
        }
        text[at] = 0;
        ++s->logs;
        io->log(io->context, text);
    }
}
int icp_await(const struct icp_io *io, struct icp_state *s, uint32_t type, uint32_t *packet, uint32_t cap, unsigned ms)
{
    for (unsigned waited = 0; waited <= ms; ++waited) {
        const uint32_t irq = io->read(io->context, IcpIrq, IcpIrqStatus);
        if (irq) {
            io->write(io->context, IcpIrq, IcpIrqClear, irq);
            io->write(io->context, IcpIrq, IcpIrqCommand, 2);
            s->irq |= irq;
        }
        read_log(io, s);
        int words;
        while ((words = icp_receive(io, IcpRingMessage, packet, cap)) > 0) {
            ++s->messages;
            if (packet[1] == type) return words;
            s->odd = packet[1];
        }
        if (words < 0) return words;
        if (irq & IcpIrqBite) {                                  /* the firmware hangs */
            io->write(io->context, IcpWatchdog, IcpDogControl, 0);
            io->write(io->context, IcpWatchdog, IcpDogClear, 1);
            ++s->bites;
            return -5;
        }
        io->sleep(io->context, 1);
        ++s->slept;
    }
    return -60;
}
int icp_hello(const struct icp_io *io, struct icp_state *s)
{
    static const struct {uint8_t gp; uint32_t address, size;} regions[] = {
        {IcpGpShared, ICP_SHARED, ICP_SHARED_SIZE}, {IcpGpHeap, ICP_UNCACHED + IcpAtHeap, IcpHeapSize + IcpPage}, {IcpGpTrace, ICP_TRACE, ICP_TRACE_SIZE},
        {IcpGpIo, ICP_IO, ICP_IO_SIZE}, {IcpGpIo2, 0, 0}, {IcpGpUncached, ICP_UNCACHED, ICP_UNCACHED_SIZE}, {IcpGpDevice, 0, 0},
    };
    uint32_t packet[64] = {0};
    int rc;
    step(io, s, IcpStepReady, "the firmware gets its memory");
    io->write(io->context, IcpCsr, ICP_GP(IcpGpTable), ICP_UNCACHED + IcpAtTable);
    io->write(io->context, IcpCsr, ICP_GP(IcpGpCrash), ICP_UNCACHED + IcpAtCrash);
    for (unsigned i = 0; i < sizeof regions / sizeof *regions; ++i) {
        io->write(io->context, IcpCsr, ICP_GP(regions[i].gp), regions[i].address);
        io->write(io->context, IcpCsr, ICP_GP(regions[i].gp + 1u), regions[i].size);
    }
    io->say(io->context, "the firmware is asked to begin");
    io->write(io->context, IcpCsr, ICP_GP(IcpGpRequest), 1);
    io->say(io->context, "has it begun");
    while ((s->ready = io->read(io->context, IcpCsr, ICP_GP(IcpGpReady))) != 1) {
        if (s->ready == 2) return icp_fail(io, s, -5);               /* it says no */
        if (s->waited >= 1500) return icp_fail(io, s, -60);
        io->sleep(io->context, 1);
        ++s->waited;
    }
    s->version = io->read(io->context, IcpCsr, ICP_GP(IcpGpVersion));
    io->say(io->context, "it has");
    io->write(io->context, IcpIrq, IcpIrqMask, IcpIrqMessage | IcpIrqBite);

    step(io, s, IcpStepInit, "the first message");
    const uint32_t init[2] = {sizeof init, IcpCmdInit};
    if ((rc = icp_send(io, init)) || (rc = icp_await(io, s, IcpMsgInitDone, packet, 64, 5000)) < 0) return icp_fail(io, s, rc);
    if (rc < 3) return icp_fail(io, s, -71);
    s->result = packet[2];
    if (s->result) return icp_fail(io, s, -5);
    if (rc >= 12 && packet[3]) {                                 /* one property: its number, then what the hardware is */
        s->interface_version = packet[5];
        s->device = packet[6];
        s->processors = packet[7];
        for (unsigned i = 0; i < 4; ++i) s->hardware[i] = packet[8 + i];
    }

    step(io, s, IcpStepPing, "a ping");
    const uint32_t log[6] = {sizeof log, IcpCmdProperty, 1, IcpPropertyLog, IcpLogHigh | IcpLogError | IcpLogFatal, IcpLogToRing};
    const uint32_t ping[4] = {sizeof ping, IcpCmdPing, (uint32_t)ICP_PING, (uint32_t)(ICP_PING >> 32)};
    if ((rc = icp_send(io, log)) || (rc = icp_send(io, ping)) || (rc = icp_await(io, s, IcpMsgPingAck, packet, 64, 1000)) < 0) return icp_fail(io, s, rc);
    if (rc < 4 || packet[2] != ping[2] || packet[3] != ping[3]) return icp_fail(io, s, -71);
    read_log(io, s);
    io->write(io->context, IcpIrq, IcpIrqMask, 0);
    s->step = IcpStepAnswered;
    return 0;
}
