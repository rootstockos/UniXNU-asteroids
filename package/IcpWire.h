/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The camera's image control processor (ICP, version 2): the registers and the shared memory through which its firmware is started and spoken
 * to. The numbers are facts of the interface from Nothing's kernel sources for this phone (cam_hfi, cam_icp_v2) and the stock devicetree; no
 * code is from there. Three rings lie in one piece of memory: commands to the firmware, its messages, its log. Everything is polled.
 * No kernel in here: the same code runs against a stand-in for the firmware in tests/icp_host.c. */
#ifndef ICP_WIRE_H
#define ICP_WIRE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum icp_region {IcpCsr, IcpIrq, IcpWatchdog, IcpRegions};
/* IcpCsr: general purpose register n. */
#define ICP_GP(n) (0x20u + 4u * (n))
enum {IcpGpVersion = 1, IcpGpRequest = 2, IcpGpReady = 3, IcpGpShared = 4, IcpGpTable = 6, IcpGpHeap = 7, IcpGpCrash = 10, IcpGpTrace = 11, IcpGpIo = 13,
      IcpGpIo2 = 15, IcpGpUncached = 17, IcpGpDevice = 19, IcpGps = 24};     /* from Shared on: an address, and its size in the next one */
/* IcpIrq. */
enum {IcpIrqMask = 0, IcpIrqClear = 4, IcpIrqStatus = 0xc, IcpIrqCommand = 0x10, IcpDoorbell = 0x124, IcpFault = 0x128};
enum {IcpIrqMessage = 1u << 2, IcpIrqBite = 1u << 4};
/* IcpWatchdog. */
enum {IcpDogControl = 8, IcpDogClear = 0xc};

/* The camera block's top registers (CPAS): the gate of its bus. Closed, what the processor asks of the memory never arrives. Bit 0 of the status:
 * open; bit 1: it refuses to close. */
#define ICP_TOP 0x0ac13000u
enum {IcpGateControl = 0x14, IcpGateStatus = 0x18, IcpGateOpen = 1, IcpGateRefuses = 2};

/* The address space of the firmware, from the devicetree. The first piece of the uncached region is our memory; the rest is only announced. */
enum {IcpPage = 0x1000, IcpHeapSize = 0x100000, IcpCrashSize = 0x1000, IcpCommandWords = 0x800, IcpMessageWords = 0x800, IcpLogWords = 0x6400};
#define ICP_SHARED 0x04800000u
#define ICP_SHARED_SIZE 0x0fc00000u
#define ICP_UNCACHED 0x14400000u
#define ICP_UNCACHED_SIZE 0x00700000u
#define ICP_TRACE 0x14b00000u         /* not mapped: only used when asked to trace */
#define ICP_TRACE_SIZE 0x00100000u
#define ICP_IO 0x14c00000u
#define ICP_IO_SIZE 0xea300000u
/* Our memory, with an empty page behind each part. */
enum {IcpAtHeap = 0, IcpAtTable = IcpAtHeap + IcpHeapSize + IcpPage, IcpAtCommand = IcpAtTable + 2 * IcpPage, IcpAtMessage = IcpAtCommand + 3 * IcpPage,
      IcpAtLog = IcpAtMessage + 3 * IcpPage, IcpAtCrash = IcpAtLog + 26 * IcpPage, IcpMemory = 0x200000};
#if defined(__cplusplus)
static_assert(IcpAtLog + IcpLogWords * 4 <= IcpAtCrash && IcpAtCrash + 2 * IcpPage + 4 <= IcpMemory, "ICP memory");
#else
_Static_assert(IcpAtLog + IcpLogWords * 4 <= IcpAtCrash && IcpAtCrash + 2 * IcpPage + 4 <= IcpMemory, "ICP memory");
#endif

/* The table: six words, then a header of 0x3bc bytes for each of four rings, of which three are used; its fields are 64 bytes apart. */
enum {IcpTableHeader = 0x18, IcpRingHeader = 0x3bc, IcpRings = 3, IcpTableSize = IcpTableHeader + 4 * IcpRingHeader};
enum {IcpRingCommand, IcpRingMessage, IcpRingLog};
enum {IcpRingActive, IcpRingStart, IcpRingType, IcpRingWords, IcpRingPacket, IcpRingDropped, IcpRingRxMark, IcpRingTxMark, IcpRingRxAsk, IcpRingTxAsk,
      IcpRingRxIrq, IcpRingTxIrq, IcpRingRead, IcpRingWrite};
#define ICP_FIELD(ring, field) (IcpAtTable + IcpTableHeader + (ring) * IcpRingHeader + 0x3cu + 0x40u * (field))

/* Packets: size in bytes, type, then what the type says. */
enum {IcpCmdInit = 0x10001, IcpCmdProperty = 0x10003, IcpCmdPing = 0x10005, IcpMsgInitDone = 0x20001, IcpMsgLog = 0x20003, IcpMsgPingAck = 0x20006,
      IcpMsgEvent = 0x20008};
enum {IcpPropertyLog = 1, IcpLogToRing = 1, IcpLogHigh = 4, IcpLogError = 8, IcpLogFatal = 16};
#define ICP_PING UINT64_C(0x3a5c0de5a5e7031d)

struct icp_io {
    void *context;
    uint32_t (*read)(void *context, uint32_t region, uint32_t at);
    void (*write)(void *context, uint32_t region, uint32_t at, uint32_t value);     /* after all that was stored before it */
    void (*sleep)(void *context, unsigned ms);
    void (*say)(void *context, const char *step);     /* before each step, so that a hang has a name */
    void (*log)(void *context, const char *text);     /* a line of the firmware's own log */
    volatile uint32_t *memory;                        /* IcpMemory bytes, uncached, seen by the firmware at ICP_UNCACHED */
};
enum icp_step {IcpStepNone, IcpStepReady, IcpStepInit, IcpStepPing, IcpStepAnswered};
struct icp_state {
    int32_t step, error;                              /* the step reached; with an error, the one that failed */
    uint32_t version, ready, waited;                  /* of the firmware; its answer to the start, and ms until then */
    uint32_t interface_version, device, processors, hardware[4], result;     /* what it said of itself */
    uint32_t irq, fault, messages, logs, odd;         /* interrupt bits seen; packets; the type of the last one nobody asked for */
    uint32_t taken;                                   /* at an error: how many words of our commands it has read */
    uint32_t gp[IcpGps];                              /* at an error */
    uint32_t slept, bites;                            /* ms waited for answers in all; the firmware's watchdog */
    char crash[96];
};
/* Fills the memory (all zero before). */
void icp_prepare(const struct icp_io *io);
/* Once the firmware runs: hands it the memory, then says hello twice. 0, or the error that is in the state, too. */
int icp_hello(const struct icp_io *io, struct icp_state *s);
/* The gate, with the processor's clock running; at: ICP_TOP. status: the first one, and in the high half the last one. 0, or -60. */
int icp_gate(volatile uint32_t *at, bool open, void (*sleep)(void *context, unsigned ms), uint32_t *status);
/* For the tests: a packet into the ring of commands; the next one out of another ring: its words, 0 none, or an error. */
int icp_send(const struct icp_io *io, const uint32_t *packet);
int icp_receive(const struct icp_io *io, unsigned ring, uint32_t *packet, uint32_t cap);
/* For IcpPicture.c: until a message of this type comes, with the interrupt of messages on: its words, or an error. And after an error: what the
 * firmware left behind, into the state. */
int icp_await(const struct icp_io *io, struct icp_state *s, uint32_t type, uint32_t *packet, uint32_t cap, unsigned ms);
int icp_fail(const struct icp_io *io, struct icp_state *s, int error);
#ifdef __cplusplus
}
#endif
#endif
