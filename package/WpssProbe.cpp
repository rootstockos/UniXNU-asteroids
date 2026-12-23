// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the WiFi processor (WPSS) of the Nothing Phone (3a) (SM7635). The WCN6750's WLAN firmware runs on the WPSS (a q6v5 behind
// PAS); the host starts it, then reaches the WLAN firmware's QMI services (WLFW) through the IPC router on the WPSS's GLINK edge. Linux does
// the same in qcom_q6v5_pas (sc7280 wpss) and ath11k_ahb (WCN6750). This file starts the WPSS on the ADSP thread with that thread's
// machinery (AsteroidsRemote.h): the IPCC line, the AOSS mailbox, the RPMh TCS and the SMEM mutex are shared, so one thread owns them.
//
// Devicetree facts (stock 3a devicetree, remoteproc-wpss@9bb00000 "qcom,volcano-wpss-pas" and qcom,smp2p-wpss): carveout wpss_mem
// 0x9bb00000 + 0x1900000; firmware "qca6750/wpss.mdt"; proxy supplies cx.lvl and mx.lvl at level 384 (cx-uV-uA <0x180 ...>); AOSS
// load_state "wpss" (qcom,signal-aop); SMP2P items 617 (in) and 616 (out), remote pid 13, IPCC client 24 signal 2; entries
// master-kernel (bit 0 stop) out, slave-kernel in (fatal 0, ready 1, handover 2, stop ack 3); the WLAN entries "wlan", "wlan_soc_wake",
// "wlan_ep_power_save" out and "wlan", "wlan_soc_wake" in (icnss2's, ath11k uses "wlan" for wake from WoW); GLINK edge "wpss" with IPCC
// client 24 signal 0 and channel IPCRTR (intents 0x800 x5, 0x2000 x3, 0x4400 x2). PAS id 6 and crash reason SMEM item 626 are Linux's
// sc7280 values (qcom_q6v5_pas.c), the closest upstream WPSS.
//
// wifi=1 surveys (SMEM partition and items, the WPSS's SMP2P state) and writes nothing; wifi=2 starts the WPSS and runs the IPC router
// on its edge so the services it announces show in the log. With wifi=5 the router link is handed to the WiFi module (asteroids_wpss_qrtr_*)
// instead. wifi-fw=PATH names the image (as sheng_fw_open takes it); otherwise the firmware partition's qca6750/wpss and wpss are tried.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "QcomGlink.h"
#include "QcomQrtr.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
}
#include "AsteroidsRemote.h"

// [0] stage (see Stage; negative: the step that failed), [1] last error, [2] doorbells serviced, [3] the WPSS's slave-kernel bits (-1 no
// item), [4] items (bit 0 SMP2P in 617, 1 out 616, 2 GLINK 478, 3 479, 4 480, 8 the partition with pid 13), [5] wpss image KiB, [6] ms
// from auth_and_reset to "ready", [7] GLINK messages in, [8] out, [9] IPCRTR up | version agreed << 14 | link broken << 15, [10] last
// SCM x0, [11] QRTR packets in, [12] the WPSS's node (-1 before its hello), [13] services announced, [14] WLFW (69) instance (-1 none),
// [15] the WPSS's inbound "wlan" bits | "wlan_soc_wake" bits << 8 | firmware source index << 16 | module packets queued << 20
extern "C" {volatile int32_t native_wpss_stats[16]; char native_wpss_text[96]; char native_wpss_services[160]; char native_wpss_files[256];
            volatile uint32_t native_wpss_wlen[4]; char native_wpss_crash[224];}
extern "C" int asteroids_modem_list(const char *path, char *out, size_t cap);
extern "C" int boot_log_export_put(uint32_t, uint32_t, uint32_t, const void *, uint32_t);
// The WPSS memory dump after a fatal error: [0] stage (1 wanted, 2 stop asked, 3 shut down, 4 mapped, 5 exported; negative: failed there),
// [1] status, [2] KiB exported, [3] ms from the fatal error to the end. asteroids_wifi_quiet: the WiFi worker stopped touching the chip.
extern "C" {volatile int32_t asteroids_wpss_dump[4]; volatile int asteroids_wifi_quiet;}
// The WPSS restart after a fatal error (wifi-restart=0: off, the WPSS then stays down): [0] restarts begun, [1] restarts finished (the
// WPSS ready again and its GLINK edge set up), [2] status of the last (0 or the failed step's error), [3] ms from the fatal error to ready.
extern "C" {volatile int32_t asteroids_wpss_restart[4];}
// The step the restart is in: the WiFi worker logs each change. wifi-restart-pace=MS (default 0) pauses after each step, so the log's
// 2 s slots show the last one reached (for a hang during the restart). 1 shutdown done, 2 link down sent, 3 SMP2P reset, 4 load state off,
// 5 load state on, 6 proxy votes, 7 image loaded and started, 8 ready, 9 GLINK up.
extern "C" {volatile int32_t asteroids_wpss_restart_step;}
// The first start is decided: until then a failure in native_wpss_stats[0] may still be tried once more (the Wi-Fi worker waits).
extern "C" {volatile int asteroids_wpss_decided;}

namespace {
namespace R = asteroids_remote;
enum Stage {StPartition = 1, StSurveyed = 2, StSmp2p = 3, StLoadState = 4, StRails = 5, StStarted = 6, StReady = 7, StGlink = 8,
            StChannel = 9, StHello = 10, StWlfw = 11};
constexpr uint64_t kWpssBase = 0x9bb00000, kWpssSize = 0x1900000;
constexpr uint32_t kPasWpss = 6, kRemotePid = 13, kItemIn = 617, kItemOut = 616, kItemCrash = 626;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kSignalGlink = 0, kSignalSmp2p = 2;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kLevelProxy = 384;  // RPMH_REGULATOR_LEVEL_TURBO, the devicetree's cx-uV-uA and mx-uV-uA
constexpr uint32_t kWlfwService = 69;
constexpr uint32_t kIntentSize = 0x4400, kIntents = 6;
constexpr unsigned kQueue = 16, kPacket = 0x4400;

void fail(int step, int error) {native_wpss_stats[1] = error; native_wpss_stats[0] = -step;}
void stage(int value) {native_wpss_stats[0] = value;}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof native_wpss_text - 1; ++at) native_wpss_text[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof native_wpss_text - 1; ++i) native_wpss_text[at++] = text[i];
    native_wpss_text[at] = 0;
}

unsigned gMode;
QcomSmemPartition gPart;
bool gHavePart;
QcomSmp2p gP2p;
int gStop = -1, gWlanOut = -1, gWakeOut = -1, gPowerSaveOut = -1;
uint32_t gSlave;
bool gHandedOver, gRunning;
uint64_t gFatalAt;
unsigned gRestart = 1;
bool gRestartPending, gInRestart;
QcomGlink gGlink;
bool gGlinkStarted;
QcomGlinkChannel *gChannel;
uint8_t *gIntents;
QcomQrtr gQrtr;

// Packets for the WPSS: QRTR control answers from this side and, with wifi=5, the module's packets. Filled from any thread under gLock,
// drained on the ADSP thread.
struct Packet {uint32_t length; uint8_t data[kPacket];};
Packet *gQueue;
unsigned gHead, gCount;
IOLock *gLock;
void (*gModuleRx)(void *, const uint8_t *, uint32_t);
// With wifi=5 the router link belongs to the module: what the WPSS sends before the module attaches waits here (heap copies) and is
// handed over, in order, at the attach.
constexpr unsigned kBacklog = 32;
struct Held {uint8_t *data; uint32_t length;} *gBacklog;
unsigned gHeld;
bool gLinkWasUp, gReplayed;
void (*gModuleState)(void *, int);
void *gModuleContext;

volatile uint8_t *item(uint16_t id, uint32_t *size) {return gHavePart ? R::item(gPart, id, size) : nullptr;}
void kickSmp2p() {R::ring(R::kIpccWpss, kSignalSmp2p);}
void kickGlink(void *) {R::ring(R::kIpccWpss, kSignalGlink);}

void readCrashReason() {
    const QcomSmem &smem = R::smem();
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    const bool shared = gHavePart && !qcom_smem_find(&smem, &gPart, kItemCrash, &at, &size) && size;
    if (!shared && (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
                    qcom_smem_find(&smem, &global, kItemCrash, &at, &size) || !size))
        return;
    char text[80];
    size_t n = 0;
    for (; n < sizeof text - 1 && n < size; ++n) {const char c = (char)smem.base[at + n]; if (!c) break; text[n] = c >= 32 && c < 127 ? c : '.';}
    text[n] = 0;
    if (n) note("crash: ", text);
    // the whole reason (the note keeps 80 characters of it)
    size_t m = 0;
    for (; m < sizeof native_wpss_crash - 1 && m < size; ++m) {
        const char c = (char)smem.base[at + m];
        if (!c) break;
        native_wpss_crash[m] = c >= 32 && c < 127 ? c : '.';
    }
    native_wpss_crash[m] = 0;
}

// ---- the survey: reads only ----
void survey() {
    int32_t bits = 0;
    gHavePart = !qcom_smem_partition(&R::smem(), QCOM_SMEM_HOST_APPS, kRemotePid, &gPart);
    if (gHavePart) {
        bits |= 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) bits |= 1 << i;
    }
    native_wpss_stats[4] = bits;
    native_wpss_stats[3] = -1;
    native_wpss_stats[12] = -1;
    native_wpss_stats[14] = -1;
    if (volatile uint8_t *in = item(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) native_wpss_stats[3] = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    readCrashReason();
}

// ---- the QRTR side: the board's router (wifi=2) or the module (wifi=5) ----
bool queuePacket(const uint8_t *data, uint32_t length) {
    if (!gQueue || !length || length > kPacket) return false;
    IOLockLock(gLock);
    const bool room = gCount < kQueue;
    if (room) {
        Packet &p = gQueue[(gHead + gCount) % kQueue];
        memcpy(p.data, data, length);
        p.length = length;
        gCount++;
    }
    IOLockUnlock(gLock);
    return room;
}
int routerSend(void *, const uint8_t *packet, uint32_t length) {return queuePacket(packet, length) ? 0 : -1;}

void appendService(uint32_t service, uint32_t instance) {
    char entry[24];
    snprintf(entry, sizeof entry, "%s%x:%x", native_wpss_services[0] ? " " : "", service, instance);
    strlcat(native_wpss_services, entry, sizeof native_wpss_services);
}
void routerCounters() {
    native_wpss_stats[11] = (int32_t)gQrtr.rx_packets;
    native_wpss_stats[12] = gQrtr.hello_received ? (int32_t)gQrtr.remote_node : -1;
    native_wpss_stats[13] = (int32_t)gQrtr.remote_count;
    native_wpss_services[0] = 0;
    for (uint32_t i = 0; i < gQrtr.remote_count; ++i) {
        appendService(gQrtr.remote[i].service, gQrtr.remote[i].instance);
        if (gQrtr.remote[i].service == kWlfwService) native_wpss_stats[14] = (int32_t)gQrtr.remote[i].instance;
    }
    if (gQrtr.hello_received && native_wpss_stats[0] >= StChannel && native_wpss_stats[0] < StHello) stage(StHello);
    if (native_wpss_stats[14] >= 0 && native_wpss_stats[0] >= StChannel) stage(StWlfw);
}

// QRTR v1 header words: version, type, src node, src port, confirm, size, dst node, dst port. With the module attached, control packets
// still update the service list here (the log keeps showing what the WPSS announced).
void channelState(void *, QcomGlinkChannel *, int up) {
    gLinkWasUp = up != 0;
    if (up) {
        if (native_wpss_stats[0] >= StGlink && native_wpss_stats[0] < StChannel) stage(StChannel);
        if (gModuleRx) {if (gModuleState) gModuleState(gModuleContext, 1); return;}
        if (gMode >= 5) return;  // the module says hello when it attaches
        gQrtr.hello_sent = gQrtr.hello_received = 0;
        gQrtr.remote_count = 0;
        gQrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        qcom_qrtr_start(&gQrtr);
    } else if (gModuleRx && gModuleState) {
        gModuleState(gModuleContext, 0);
    }
}
void channelReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    if (!gModuleRx && gMode >= 5) {
        uint8_t *copy = gBacklog && gHeld < kBacklog && length ? static_cast<uint8_t *>(IOMallocData(length)) : nullptr;
        if (copy) {memcpy(copy, data, length); gBacklog[gHeld++] = {copy, length};}
        native_wpss_stats[11] = native_wpss_stats[11] + 1;
        return;
    }
    if (gModuleRx) {
        gModuleRx(gModuleContext, data, length);
        // Keep the log's list of announced services from the control packets that pass by.
        if (length >= 32 + 20 && data[4] == QCOM_QRTR_NEW_SERVER) {
            uint32_t service, instance;
            memcpy(&service, data + 32 + 4, 4);
            memcpy(&instance, data + 32 + 8, 4);
            appendService(service, instance);
            if (service == kWlfwService) native_wpss_stats[14] = (int32_t)instance;
        }
        native_wpss_stats[11] = native_wpss_stats[11] + 1;
        return;
    }
    qcom_qrtr_receive(&gQrtr, data, length);
    routerCounters();
}

void pumpSends() {
    if (!gChannel || !gChannel->up) return;
    for (;;) {
        IOLockLock(gLock);
        if (!gCount) {IOLockUnlock(gLock); break;}
        Packet *p = &gQueue[gHead];
        IOLockUnlock(gLock);
        // Only this thread takes packets off the queue, so p stays valid while the lock is dropped for the send.
        if (qcom_glink_send(&gGlink, gChannel, p->data, p->length) != QcomGlinkOk) break;
        IOLockLock(gLock);
        gHead = (gHead + 1) % kQueue;
        gCount--;
        IOLockUnlock(gLock);
    }
}

// Packets queued for the WPSS that do not leave for more than a second (restart13: a BDF download stalled after three chunks): the
// edge's state to the kernel log every 2 s while it lasts. q queued, tx/rx FIFO head:tail and room, our channel's state and the
// remote's intents (id:size, b busy).
uint32_t gStaleIndices[4];   // the edge's indices the last restart found (and zeroed)
void glinkStallReport() {
    static uint64_t since, lastAt;
    static uint32_t lastTx;
    const uint64_t now = mach_absolute_time();
    uint64_t ms = 0;
    if (!gCount || gGlink.tx_messages != lastTx) {since = now; lastTx = gGlink.tx_messages; return;}
    absolutetime_to_nanoseconds(now - since, &ms); ms /= 1000000;
    if (ms < 1000) return;
    uint64_t gap = 0;
    absolutetime_to_nanoseconds(now - lastAt, &gap);
    if (lastAt && gap < 2000000000ull) return;
    lastAt = now;
    char intents[96] = "";
    const QcomGlinkChannel *c = gChannel;
    if (c)
        for (unsigned k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
            if (c->remote[k].valid) {
                char e[20]; snprintf(e, sizeof e, " %x:%x%s", c->remote[k].id, c->remote[k].size, c->remote[k].busy ? "b" : "");
                strlcat(intents, e, sizeof intents);
            }
    const QcomGlinkFifo &t = gGlink.tx, &r = gGlink.rx;
    IOLog("wpss: glink stalled %llu ms: q %u (%u bytes) tx %x:%x room %u rx %x:%x avail %u msgs %u/%u dropped %u broken %u "
          "ch up %u asked %u intents%s; restart found %x %x %x %x\n", ms, gCount, gCount ? gQueue[gHead].length : 0, *t.head, *t.tail, qcom_glink_tx_avail(&t),
          r.data ? *r.head : 0, r.data ? *r.tail : 0, qcom_glink_rx_avail(&r), gGlink.rx_messages, gGlink.tx_messages, gGlink.dropped,
          gGlink.broken, c ? c->up : 0, c ? c->intent_asked : 0, intents,
          gStaleIndices[0], gStaleIndices[1], gStaleIndices[2], gStaleIndices[3]);
}

void serviceSmp2p() {
    if (!gP2p.in) {
        if (volatile uint8_t *in = item(kItemIn, nullptr)) gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
        else return;
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed)) kickSmp2p();
    gSlave = value;
    native_wpss_stats[3] = (int32_t)value;
    const int wlan = qcom_smp2p_find_in(&gP2p, "wlan"), wake = qcom_smp2p_find_in(&gP2p, "wlan_soc_wake");
    native_wpss_stats[15] = (native_wpss_stats[15] & ~0xffff) | (int32_t)((wlan >= 0 ? qcom_smp2p_in_value(&gP2p, wlan) & 0xff : 0) |
                                                                         (wake >= 0 ? (qcom_smp2p_in_value(&gP2p, wake) & 0xff) << 8 : 0));
    if (changed & value & kFatal) {
        readCrashReason();
        if (gRunning && !asteroids_wpss_dump[0]) {asteroids_wpss_dump[0] = 1; gFatalAt = mach_absolute_time();}
    }
    if ((value & kHandover) && !gHandedOver) {
        gHandedOver = true;
        R::voteRails("cx.lvl", "mx.lvl", 0, 0);  // the WPSS holds its own votes now (Linux drops the proxy votes at handover)
    }
}

// A message for the AOP from another thread (the WLAN worker's wlan_pdc configuration, as icnss2 sends over the same QMP channel):
// kept here and sent by this thread, which owns the AOSS QMP mailbox. gAopResult: 1 pending, 0 sent and acknowledged, negative failed.
char gAop[64];
volatile int gAopPending;
volatile int32_t gAopResult = 1;
void serviceAop() {
    if (!gAopPending) return;
    gAopResult = R::qmp(gAop);
    gAopPending = 0;
}
void serviceGlink() {
    if (!gGlinkStarted) return;
    if (!gGlink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(&gGlink, rx, size);
    }
    qcom_glink_poll(&gGlink);
    pumpSends();
    native_wpss_stats[7] = (int32_t)gGlink.rx_messages;
    native_wpss_stats[8] = (int32_t)gGlink.tx_messages;
    native_wpss_stats[9] = (int32_t)((gChannel && gChannel->up ? 1u : 0u) | (uint32_t)gGlink.version_agreed << 14 |
                                     (uint32_t)gGlink.broken << 15);
    if (gGlink.unknown_opens && strncmp(native_wpss_text, "crash: ", 7)) note("open: ", gGlink.unknown_names);
    if (gGlink.version_agreed && native_wpss_stats[0] >= StReady && native_wpss_stats[0] < StGlink) stage(StGlink);
}

// The module attached (from its thread): the link state and the packets held for it, on this thread.
void replay() {
    if (gReplayed || !gModuleRx) return;
    gReplayed = true;
    if (gLinkWasUp && gModuleState) gModuleState(gModuleContext, 1);
    for (unsigned i = 0; i < gHeld; ++i) {
        gModuleRx(gModuleContext, gBacklog[i].data, gBacklog[i].length);
        IOFreeData(gBacklog[i].data, gBacklog[i].length);
    }
    gHeld = 0;
}
// The WPSS's memory after a fatal error (wifi-dump=0: off), as Linux's remoteproc coredump takes it for a crashed q6v5_pas: the stop
// request on master-kernel (bit 0) with up to 1 s for the stop acknowledgement (slave-kernel bit 3), then PAS_SHUTDOWN, which gives the
// carveout back to this side; then the whole carveout (0x9bb00000 + 25 MiB, the firmware's c0000000+ data at pa = va - 0xc0000000 +
// 0x9bc00000) goes to BootLog's export region as a RAM dump (a generation with the top bit set, which the boot's later exports leave
// alone), and scripts/pull-asteroids-log.py fetches it as wpss-minidump.bin. First the WiFi worker must have quiesced the module (up to 5 s).
// Purpose: wal_rx_fill_remote_pkt's copy engine state (its channel table, CE8 ring and error record) when the copy never completed.
void dumpAfterFatal() {
    if (asteroids_wpss_dump[0] != 1) return;
    unsigned want = gRestart ? 0 : 1;   // the dump is ciphertext anyway (dump1, md4): only on request when the WPSS restarts
    PE_parse_boot_argn("wifi-dump", &want, sizeof want);
    if (!want && !gRestart) {asteroids_wpss_dump[0] = -1; return;}
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - gFatalAt, &ns);
    if (!asteroids_wifi_quiet && ns < 5000000000ull) return;   // again on the next round
    auto finish = [](int stage, int status) {
        uint64_t n = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - gFatalAt, &n);
        asteroids_wpss_dump[1] = status; asteroids_wpss_dump[3] = (int32_t)(n / 1000000); asteroids_wpss_dump[0] = stage;
    };
    if (gStop >= 0) {
        qcom_smp2p_update(&gP2p, gStop, 1, 1);
        kickSmp2p();
        asteroids_wpss_dump[0] = 2;
        R::waitUntil(1000, [](void *) {serviceSmp2p(); return (gSlave & (1u << 3)) != 0;}, nullptr);
    }
    R::pasShutdown(kPasWpss);
    gRunning = false;
    asteroids_wpss_dump[0] = 3;
    if (gRestart) gRestartPending = true;
    if (!want) {finish(3, 0); return;}
    // The full carveout reads as ciphertext from this side (dump1: no page matched the image), so the export is the minidump instead
    // (Linux qcom_common.c qcom_minidump): SMEM item 602, the global table (status, revision, enabled, subsystem count, then per subsystem
    // status, enabled, encryption status, encryption required, region count, regions base pointer), each subsystem's region table
    // (name[16], sequence, valid, address, size: 40 bytes) and the regions themselves. Only memory in the WPSS carveout or SMEM
    // (0x81d00000 + 2 MiB, the stock smem_region) is read; other regions are listed without their bytes.
    IODeviceMemory *device = IODeviceMemory::withRange(kWpssBase, kWpssSize);
    IOMemoryMap *map = device ? device->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (device) device->release();
    if (!map) {finish(-4, -1); return;}
    asteroids_wpss_dump[0] = 4;
    const uint8_t *carve = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    const QcomSmem &smem = R::smem();
    constexpr uint64_t kSmemPa = 0x81d00000, kSmemSize = 0x200000;
    // SMEM is a Device mapping: memcpy's unaligned and paired loads fault there (md2 and md3 froze right after the fatal error), so
    // whatever lies in SMEM is first copied to the heap with aligned 32-bit reads, and only the copy is handed on.
    constexpr uint32_t kCopyBytes = 2u << 20;
    uint8_t *copies = static_cast<uint8_t *>(IOMallocData(kCopyBytes));
    uint32_t copied = 0;
    auto fromSmem = [&](uint32_t offset, uint32_t size) -> const uint8_t * {
        const uint32_t words = (size + 3) / 4;
        if (!copies || (offset & 3) || words * 4 > kCopyBytes - copied) return nullptr;
        uint32_t *to = reinterpret_cast<uint32_t *>(copies + copied);
        const volatile uint32_t *from = reinterpret_cast<const volatile uint32_t *>(smem.base + offset);
        for (uint32_t w = 0; w < words; ++w) to[w] = from[w];
        copied += (words * 4 + 7) & ~7u;
        return reinterpret_cast<const uint8_t *>(to);
    };
    auto at = [&](uint64_t pa, uint64_t size) -> const uint8_t * {
        if (!size) return nullptr;
        if (pa >= kWpssBase && pa + size <= kWpssBase + kWpssSize && pa + size > pa) return carve + (pa - kWpssBase);
        if (pa >= kSmemPa && pa + size <= kSmemPa + kSmemSize && pa + size <= kSmemPa + smem.size)
            return fromSmem((uint32_t)(pa - kSmemPa), (uint32_t)size);
        return nullptr;
    };
    QcomSmemPartition global;
    uint32_t tocAt = 0, tocSize = 0;
    const bool haveToc = !qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) &&
                         !qcom_smem_find(&smem, &global, 602, &tocAt, &tocSize) && tocSize >= 16;
    const uint8_t *toc = haveToc ? fromSmem(tocAt, tocSize) : nullptr;
    // the blob: "WPSSMD01", u32 toc size, the toc; per subsystem with a readable region table: "SSUB", u32 index, u32 count, the table;
    // per region whose bytes are readable: "REGN", u32 subsystem, u32 region, u32 size, the bytes
    struct Piece {const void *data; uint32_t size;};
    // heap, not static: the kernel's __DATA has no room for 64 KiB of tables (md1's first link)
    constexpr unsigned kPieces = 2048;
    Piece *pieces = static_cast<Piece *>(IOMallocData(kPieces * sizeof(Piece)));
    uint32_t (*heads)[4] = static_cast<uint32_t (*)[4]>(IOMallocData(kPieces * 4 * sizeof(uint32_t)));
    if (!pieces || !heads) {
        if (pieces) IOFreeData(pieces, kPieces * sizeof(Piece));
        if (heads) IOFreeData(heads, kPieces * 4 * sizeof(uint32_t));
        map->release(); if (copies) IOFreeData(copies, kCopyBytes); finish(-4, -2); return;
    }
    unsigned n = 0, h = 0; uint64_t total = 0;
    auto add = [&](const void *data, uint32_t size) {if (n < kPieces && size) {pieces[n++] = {data, size}; total += size;}};
    static const char magic[8] = {'W','P','S','S','M','D','0','1'};
    add(magic, 8);
    static uint32_t tocLen; tocLen = toc ? tocSize : 0;
    add(&tocLen, 4);
    if (toc) add(toc, tocSize);
    if (toc) {
        uint32_t count = 0; memcpy(&count, toc + 12, 4);
        for (uint32_t i = 0; i < count && i < 16 && 16 + (i + 1) * 32 <= tocSize; ++i) {
            const uint8_t *ss = toc + 16 + i * 32;   // le32 x5, then the le64 base pointer at its natural alignment (+24)
            uint32_t regions = 0; uint64_t base = 0;
            memcpy(&regions, ss + 16, 4); memcpy(&base, ss + 24, 8);
            if (!regions || regions > 256 || h >= 2040) continue;
            const uint8_t *table = at(base, (uint64_t)regions * 40);
            if (!table) continue;
            heads[h][0] = 0x42555353u; heads[h][1] = i; heads[h][2] = regions; add(heads[h], 12); ++h;
            add(table, regions * 40);
            for (uint32_t r = 0; r < regions && h < 2040; ++r) {
                uint64_t ra = 0, rs = 0; memcpy(&ra, table + r * 40 + 24, 8); memcpy(&rs, table + r * 40 + 32, 8);
                if (!rs || rs > (16u << 20)) continue;
                const uint8_t *bytes = at(ra, rs);
                if (!bytes) continue;
                heads[h][0] = 0x4e474552u; heads[h][1] = i; heads[h][2] = r; heads[h][3] = (uint32_t)rs; add(heads[h], 16); ++h;
                add(bytes, (uint32_t)rs);
            }
        }
    }
    const uint32_t generation = 0x80000000u | 0x5751u;
    int status = total > (100u << 20) ? -11 : 0;
    uint32_t off = 0;
    for (unsigned i = 0; i < n && !status; ++i) {
        // pieces go in at most 1 MiB at a time
        for (uint32_t done = 0; done < pieces[i].size && !status;) {
            const uint32_t piece = pieces[i].size - done < (1u << 20) ? pieces[i].size - done : (1u << 20);
            status = boot_log_export_put(generation, (uint32_t)total, off, (const uint8_t *)pieces[i].data + done, piece);
            done += piece; off += piece;
        }
        if (!status) asteroids_wpss_dump[2] = (int32_t)(off >> 10);
    }
    map->release();
    IOFreeData(pieces, kPieces * sizeof(Piece));
    IOFreeData(heads, kPieces * 4 * sizeof(uint32_t));
    if (copies) IOFreeData(copies, kCopyBytes);
    finish(status ? -5 : 5, status ? status : (int32_t)(haveToc ? tocSize : 0xfff));
}
// The WPSS again after a fatal error, as Linux's remoteproc recovery does for a crashed q6v5_pas (rproc_trigger_recovery: stop, then
// start): the GLINK edge goes away (the module's router link down, so ath11k's QMI client sees its server leave and sets RECOVERY), the
// stop bit is cleared and the AOSS load state toggled, then the same load, authenticate-and-reset and ready wait as the first start
// (with the proxy votes until handover) and a fresh GLINK edge. The firmware's slave-kernel item still shows the dead firmware's bits
// (fatal, ready, handover) until the new one rewrites it, so ready counts only with the fatal bit clear, and the handover only after that.
int openAndBoot(const char *chosen);
bool startGlink();
void wlanReset(unsigned ms);
void restartAfterFatal() {
    unsigned pace = 0;
    PE_parse_boot_argn("wifi-restart-pace", &pace, sizeof pace);
    auto step = [pace](int n) {asteroids_wpss_restart_step = n; IOLog("wpss: restart step %d\n", n); if (pace) IOSleep(pace);};
    step(1);
    gRestartPending = false;
    gInRestart = true;
    asteroids_wpss_restart[0] = asteroids_wpss_restart[0] + 1;
    auto done = [](int status) {
        uint64_t n = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - gFatalAt, &n);
        asteroids_wpss_restart[2] = status; asteroids_wpss_restart[3] = (int32_t)(n / 1000000);
        if (!status) asteroids_wpss_restart[1] = asteroids_wpss_restart[1] + 1;
        gInRestart = false;
    };
    // the edge and the router link
    gGlinkStarted = false;
    gChannel = nullptr;
    gLinkWasUp = false;
    IOLockLock(gLock); gHead = gCount = 0; IOLockUnlock(gLock);   // what was queued for the dead firmware
    if (gModuleState) gModuleState(gModuleContext, 0);
    // The edge's FIFO indices (tx tail, tx head, rx tail, rx head) as at a fresh boot, while the WPSS is down: qcom_glink_init resets only
    // the two this side writes, and the dead firmware's two would otherwise stand until the new firmware rewrites them; without the restart
    // pauses the first poll right after ready could take a stale rx head for messages (restart13: the third restart's link stalled).
    if (volatile uint8_t *desc = item(kItemGlinkDesc, nullptr)) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
        for (unsigned i = 0; i < 4; ++i) gStaleIndices[i] = d[i];
        IOLog("wpss: restart glink indices were %x %x %x %x\n", d[0], d[1], d[2], d[3]);
        for (unsigned i = 0; i < 4; ++i) d[i] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    step(2);
    // outbound SMP2P back to a fresh start's values
    if (gStop >= 0) qcom_smp2p_update(&gP2p, gStop, 1, 0);
    const int wlan[3] = {gWlanOut, gWakeOut, gPowerSaveOut};
    for (int e : wlan) if (e >= 0) qcom_smp2p_update(&gP2p, e, 0xffffffffu, 0);
    kickSmp2p();
    step(3);
    R::qmp("{class: image, res: load_state, name: wpss, val: off}");
    unsigned wlreset = 100;  // wifi-restart-wlreset=0: the chip's WLAN reset left alone
    PE_parse_boot_argn("wifi-restart-wlreset", &wlreset, sizeof wlreset);
    if (wlreset) {wlanReset(wlreset); IOLog("wpss: restart wl_en pulsed low %u ms\n", wlreset);}
    step(4);
    int rc = R::qmp("{class: image, res: load_state, name: wpss, val: on}");
    if (rc) {fail(StLoadState, rc); done(-StLoadState); return;}
    step(5);
    if ((rc = R::voteRails("cx.lvl", "mx.lvl", kLevelProxy, kLevelProxy))) {fail(StRails, rc); done(-StRails); return;}
    step(6);
    gHandedOver = true;   // the dead firmware's handover bit is still there: not before the new firmware is ready
    gRunning = true;
    char chosen[80] = "";
    const bool have = PE_parse_boot_argn("wifi-fw", chosen, sizeof chosen) && chosen[0];
    if ((rc = openAndBoot(have ? chosen : nullptr))) {
        fail(StStarted, rc); gRunning = false; R::voteRails("cx.lvl", "mx.lvl", 0, 0); done(-StStarted); return;
    }
    stage(StStarted);
    asteroids_wpss_restart_step = 7;
    IOLog("wpss: restart step 7 (image started)\n");
    const bool ready = R::waitUntil(10000, [](void *) {serviceSmp2p(); return (gSlave & kReady) && !(gSlave & kFatal);}, nullptr);
    if (!ready) {
        readCrashReason();
        fail(StReady, -60);
        R::pasShutdown(kPasWpss);
        gRunning = false;
        R::voteRails("cx.lvl", "mx.lvl", 0, 0);
        done(-StReady);
        return;
    }
    stage(StReady);
    step(8);
    gHandedOver = false;
    serviceSmp2p();
    if (!startGlink()) {IOLog("wpss: restart glink failed\n"); done(-StGlink); return;}
    asteroids_wpss_restart_step = 9;
    IOLog("wpss: restart step 9 (glink up)\n");
    asteroids_wpss_dump[0] = 0;   // the next fatal error is noticed again
    done(0);
}
void service() {
    if (gRestartPending && !gInRestart) restartAfterFatal();
    if (!gRunning) return;
    dumpAfterFatal();
    if (gRestartPending && !gInRestart) restartAfterFatal();
    if (!gRunning) return;
    replay();
    native_wpss_stats[2] = native_wpss_stats[2] + 1;
    serviceSmp2p();
    serviceGlink();
    native_wpss_stats[15] = (native_wpss_stats[15] & ~(0xf << 20)) | (int32_t)((gCount & 0xf) << 20);
    glinkStallReport();
}

// What the firmware partition holds for the WiFi processor, for the log: the WPSS, board data and regulatory names in image/ (and the
// subdirectories there), then everything in image/qca6750/.
bool has(const char *t, size_t n, const char *k) {
    for (size_t i = 0; i + strlen(k) <= n; ++i) {
        size_t j = 0;
        while (k[j] && (t[i + j] | 0x20) == (k[j] | 0x20)) ++j;
        if (!k[j]) return true;
    }
    return false;
}
// image/: directories and the WLAN names; image/qca6750/: everything but the WPSS image's own segments (wpss.bNN).
bool wanted(const char *t, size_t n) {
    static const char *const keys[] = {"wpss", "bdw", "regdb", "wlan", "qca", "wcn"};
    if (n && t[n - 1] == '/') return true;
    for (const char *k : keys) if (has(t, n, k)) return true;
    return false;
}
void appendNames(const char *all, bool (*keep)(const char *, size_t)) {
    for (const char *t = all; *t;) {
        size_t n = 0;
        while (t[n] && t[n] != ' ') ++n;
        if (keep(t, n) && strlen(native_wpss_files) + n + 2 < sizeof native_wpss_files) {
            if (native_wpss_files[0]) strlcat(native_wpss_files, " ", sizeof native_wpss_files);
            strncat(native_wpss_files, t, n);
        }
        t += n;
        while (*t == ' ') ++t;
    }
}
void listFirmware() {
    constexpr size_t kList = 4096;
    char *all = static_cast<char *>(IOMallocData(kList));
    if (!all) return;
    native_wpss_files[0] = 0;
    if (!asteroids_modem_list("image", all, kList)) appendNames(all, wanted);
    if (!asteroids_modem_list("image/qca6750", all, kList)) {
        strlcat(native_wpss_files, " | qca6750:", sizeof native_wpss_files);
        appendNames(all, [](const char *t, size_t n) {return !(n == 8 && has(t, n, "wpss.b"));});
    }
    IOFreeData(all, kList);
}

// ---- the bring-up ----
int openAndBoot(const char *chosen) {
    const char *sources[3] = {"modem:qca6750/wpss", "modem:wpss", nullptr};
    if (chosen) {sources[0] = chosen; sources[1] = nullptr;}
    static const uint32_t pauses[] = {1, 2, 4, 8, 16, 30, 30};
    int rc = -1;
    for (unsigned attempt = 0;; ++attempt) {
        for (unsigned s = 0; sources[s]; ++s) {
            int32_t kib = 0, x0 = 0;
            rc = R::pasBoot(sources[s], kPasWpss, kWpssBase, kWpssSize, &kib, &x0);
            native_wpss_stats[10] = x0;
            if (rc == -1) continue;  // not there (or the UFS driver not up yet): the next source
            listFirmware();
            native_wpss_stats[5] = kib;
            native_wpss_stats[15] = (native_wpss_stats[15] & ~(0xf << 16)) | (int32_t)(s << 16);
            note("fw: ", sources[s]);
            return rc;
        }
        if (attempt == sizeof pauses / sizeof pauses[0]) {listFirmware(); return rc;}
        IOSleep(pauses[attempt] * 1000);
    }
}

// The WCN6750's WLAN enable (stock devicetree bt_wcn6750: qcom,wl-reset-gpio = <&tlmm 44>), which Android's Bluetooth power driver drives;
// nothing does here, and with it low the firmware asserted in whal_wmac_transition_to_fw_ctrl at the first vdev. Driven high before the
// WPSS starts (wifi-wlen=0 leaves it). TLMM 0xf100000, 0x1000 per pin: config at +0 (bit 9 output enable), in/out at +4 (bit 1 the level).
// [0] config before | in/out before << 16, [1] config | in/out after << 16
constexpr uint64_t kTlmm = 0xf100000;
constexpr unsigned kWlEnPin = 44;
void wlanEnable() {
    unsigned want = 1;
    PE_parse_boot_argn("wifi-wlen", &want, sizeof want);
    IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + kWlEnPin * 0x1000ull, 0x1000);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!map) return;
    volatile uint32_t *pin = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    native_wpss_wlen[0] = (pin[0] & 0xffff) | (pin[1] & 0xffff) << 16;
    if (want) {
        pin[1] = 2;            // the level first, so the pin goes high the moment it drives
        pin[0] = 1u << 9;      // GPIO function, output, 2 mA, no pull
        __asm__ volatile("dsb sy" ::: "memory");
        IOSleep(50);
    }
    native_wpss_wlen[1] = (pin[0] & 0xffff) | (pin[1] & 0xffff) << 16;
    native_wpss_wlen[2] = want | 0x100;
    map->release();
}
// A WPSS restart: the WCN6750's WLAN side held in reset (low) for ms while the WPSS is down, then out of it, so the new firmware meets
// the chip as at power-on instead of in the dead firmware's state. [3] counts the pulses.
void wlanReset(unsigned ms) {
    IODeviceMemory *memory = IODeviceMemory::withRange(kTlmm + kWlEnPin * 0x1000ull, 0x1000);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (memory) memory->release();
    if (!map) return;
    volatile uint32_t *pin = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    pin[0] = 1u << 9;
    pin[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    IOSleep(ms);
    pin[1] = 2;
    __asm__ volatile("dsb sy" ::: "memory");
    IOSleep(50);
    native_wpss_wlen[1] = (pin[0] & 0xffff) | (pin[1] & 0xffff) << 16;
    native_wpss_wlen[3] = native_wpss_wlen[3] + 1;
    map->release();
}
bool start() {
    wlanEnable();
    if (native_wpss_stats[3] > 0) {fail(StSmp2p, -114); return false;}  // running already (a bootloader started it): left alone
    if (!gHavePart) {fail(StPartition, -2); return false;}
    int rc = R::allocItem(gPart, kItemOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *out = rc ? nullptr : item(kItemOut, nullptr);
    if (!out) {fail(StSmp2p, rc ? rc : -2); return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(out), 0, kRemotePid);
    gStop = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    gWlanOut = qcom_smp2p_add_entry(&gP2p, "wlan");
    gWakeOut = qcom_smp2p_add_entry(&gP2p, "wlan_soc_wake");
    gPowerSaveOut = qcom_smp2p_add_entry(&gP2p, "wlan_ep_power_save");
    R::enableDoorbell(R::kIpccWpss, kSignalSmp2p);
    R::enableDoorbell(R::kIpccWpss, kSignalGlink);
    gRunning = true;
    kickSmp2p();
    stage(StSmp2p);

    if ((rc = R::qmp("{class: image, res: load_state, name: wpss, val: on}"))) {fail(StLoadState, rc); return false;}
    stage(StLoadState);
    if ((rc = R::voteRails("cx.lvl", "mx.lvl", kLevelProxy, kLevelProxy))) {
        fail(StRails, rc); R::qmp("{class: image, res: load_state, name: wpss, val: off}"); return false;
    }
    stage(StRails);

    char chosen[80] = "";
    const bool have = PE_parse_boot_argn("wifi-fw", chosen, sizeof chosen) && chosen[0];
    const uint64_t began = mach_absolute_time();
    if ((rc = openAndBoot(have ? chosen : nullptr))) {
        if (rc == -1) note("fw: ", "no wpss image");
        fail(StStarted, rc);
        R::voteRails("cx.lvl", "mx.lvl", 0, 0);
        R::qmp("{class: image, res: load_state, name: wpss, val: off}");
        return false;
    }
    stage(StStarted);
    const bool ready = R::waitUntil(5000, [](void *) {return (gSlave & (kReady | kFatal)) != 0;}, nullptr);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    native_wpss_stats[6] = (int32_t)(ns / 1000000);
    if (!ready || (gSlave & kFatal)) {
        readCrashReason();
        fail(StReady, ready ? -5 : -60);
        R::pasShutdown(kPasWpss);
        if (!gHandedOver) R::voteRails("cx.lvl", "mx.lvl", 0, 0);
        return false;
    }
    stage(StReady);
    return true;
}

// The first start once more, through the recovery's steps (restartAfterFatal), which start from any state of the WPSS after SMP2P is set up.
// Not for a missing image: openAndBoot has waited for that already. The [wpss] row keeps the first failure's error beside the new stage.
bool startAgain() {
    const int32_t step = -native_wpss_stats[0], error = native_wpss_stats[1];
    if (!gRestart || step < StLoadState || step > StReady || (step == StStarted && error == -1)) return false;
    IOLog("wpss: the first start failed at step %d (error %d), trying once more\n", step, error);
    gFatalAt = mach_absolute_time();
    asteroids_wpss_dump[0] = 3;   // shut down, as the recovery finds it: dumpAfterFatal keeps away
    restartAfterFatal();
    const bool up = asteroids_wpss_restart[1] == 1;
    IOLog("wpss: the second start %s after %d ms (stage %d error %d)\n", up ? "worked" : "failed", asteroids_wpss_restart[3], native_wpss_stats[0],
          native_wpss_stats[1]);
    if (up) {   // the Wi-Fi worker counts restarts from its own start on
        for (unsigned i = 0; i < 4; ++i) asteroids_wpss_restart[i] = 0;
        asteroids_wpss_restart_step = 0;
    }
    return up;
}

bool startGlink() {
    int rc = R::allocItem(gPart, kItemGlinkDesc, 32);
    if (!rc) rc = R::allocItem(gPart, kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) {fail(StGlink, rc ? rc : -2); return false;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    if (gInRestart) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
        IOLog("wpss: glink items rc %d desc %p tx %p size %u, indices %x %x %x %x\n", rc, desc, txf, size, d[0], d[1], d[2], d[3]);
    }
    qcom_glink_init(&gGlink, tx, rx, kickGlink, nullptr);
    static const QcomGlinkClient client = {channelState, channelReceive};
    gChannel = qcom_glink_channel(&gGlink, "IPCRTR", kIntentSize, kIntents, gIntents, &client, nullptr, 0);
    if (!gChannel) {fail(StGlink, -12); return false;}
    gGlinkStarted = true;
    if (gInRestart) IOLog("wpss: glink channel opened\n");
    serviceGlink();
    if (gInRestart) IOLog("wpss: glink first poll done (rx %u tx %u)\n", (unsigned)gGlink.rx_messages, (unsigned)gGlink.tx_messages);
    return true;
}
}  // namespace

extern "C" void asteroids_wpss_run(void) {
    gMode = 0;
    PE_parse_boot_argn("wifi", &gMode, sizeof gMode);
    if (!gMode || native_wpss_stats[0]) return;
    PE_parse_boot_argn("wifi-restart", &gRestart, sizeof gRestart);
    survey();
    stage(StSurveyed);
    if (gMode < 2) return;
    gLock = IOLockAlloc();
    gQueue = static_cast<Packet *>(IOMallocData(sizeof(Packet) * kQueue));  // on the heap: the kernel's __DATA is tight
    gIntents = static_cast<uint8_t *>(IOMallocData(kIntentSize * kIntents));
    if (gMode >= 5) gBacklog = static_cast<Held *>(IOMallocData(sizeof(Held) * kBacklog));
    if (!gLock || !gQueue || !gIntents) {fail(StSmp2p, -12); return;}
    qcom_qrtr_init(&gQrtr, 1, routerSend, nullptr);
    asteroids_wifi_sleep_clock();  // before the WPSS powers the WCN (wifi-sleepclk; see AsteroidsWifi.cpp)
    if (start()) startGlink();
    else startAgain();
}

extern "C" void asteroids_wpss_service(void) {serviceAop(); service();}
extern "C" int asteroids_wpss_aop(const char *message) {
    if (gAopPending) return -16;
    strlcpy(gAop, message, sizeof gAop);
    gAopResult = 1;
    gAopPending = 1;
    R::wakeWpss();
    return 0;
}
extern "C" int32_t asteroids_wpss_aop_result(void) {return gAopPending ? 1 : gAopResult;}
extern "C" int asteroids_wpss_pending(void) {return gRunning && gCount != 0;}
// A turn for the ADSP thread (the WiFi worker after it quiesced the module, so the memory dump starts without waiting for an event).
extern "C" void asteroids_wpss_kick(void) {R::wakeWpss();}

// ---- the router link for the WiFi module (wifi=5): raw QRTR packets both ways ----
// attach: packets from the WPSS go to rx (on the ADSP thread; copy before returning), link changes to state. Returns 0, or -19 when the
// WPSS is not up. send: queues one packet for the WPSS from any thread; 0, or -11 when the queue is full.
extern "C" int asteroids_wpss_qrtr_attach(void (*rx)(void *, const uint8_t *, uint32_t), void (*state)(void *, int), void *context) {
    if (!gLock || native_wpss_stats[0] < StReady) return -19;
    IOLockLock(gLock);
    gModuleContext = context;
    gModuleState = state;
    gModuleRx = rx;
    IOLockUnlock(gLock);
    R::wakeWpss();
    return 0;
}
extern "C" int asteroids_wpss_qrtr_up(void) {return gChannel && gChannel->up;}
extern "C" int asteroids_wpss_qrtr_send(const void *packet, uint32_t length) {
    if (!queuePacket(static_cast<const uint8_t *>(packet), length)) return -11;
    R::wakeWpss();
    return 0;
}
// The WLAN SMP2P bits (ath11k: "wlan" wakes the firmware from WoW). From the ADSP thread or any thread: the update is one word.
extern "C" int asteroids_wpss_smp2p_wlan(uint32_t mask, uint32_t value) {
    if (gWlanOut < 0) return -19;
    qcom_smp2p_update(&gP2p, gWlanOut, mask, value);
    kickSmp2p();
    return 0;
}
// icnss2's SMP2P messages to the WLAN firmware (platform/icnss2 main.c icnss_send_smp2p): value = sequence << 16 | message, a sequence
// per entry. entry 1: "wlan_soc_wake" (4 SOC_WAKE_REQ, 5 SOC_WAKE_REL), entry 2: "wlan_ep_power_save" (6 PCI_EP_POWER_SAVE_ENTER,
// 7 PCI_EP_POWER_SAVE_EXIT), entry 0: "wlan" (1 POWER_SAVE_ENTER, 2 POWER_SAVE_EXIT); message 0 resets the entry (sequence 0). Returns
// the value written, or -19 before the WPSS runs.
extern "C" int32_t asteroids_wpss_smp2p_send(unsigned entry, uint32_t message) {
    static uint32_t sequence[3];
    const int index = entry == 0 ? gWlanOut : entry == 1 ? gWakeOut : entry == 2 ? gPowerSaveOut : -1;
    if (index < 0 || entry > 2) return -19;
    if (!message) sequence[entry] = 0;
    const uint32_t value = message ? (sequence[entry]++ & 0xffff) << 16 | message : 0;
    qcom_smp2p_update(&gP2p, index, 0xffffffffu, value);
    kickSmp2p();
    return (int32_t)value;
}
// The inbound "wlan_soc_wake" value (the firmware's acknowledgement of a wake request), -1 without the entry.
extern "C" int32_t asteroids_wpss_soc_wake_in(void) {
    const int wake = gP2p.in ? qcom_smp2p_find_in(&gP2p, "wlan_soc_wake") : -1;
    return wake >= 0 ? (int32_t)qcom_smp2p_in_value(&gP2p, wake) : -1;
}
