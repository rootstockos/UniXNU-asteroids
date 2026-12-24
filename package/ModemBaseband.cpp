// SPDX-License-Identifier: BSD-2-Clause-Patent
// The owner of the CommCenter bridge (drivers/QcomSdx70Baseband/commcenter) on this board: what transport/QcomSdx70Mpss.cpp is on the SM8550.
// Its own work: the queue of packets for the modem, the questions about the SIM that tell the bridge which subscription is ready
// (MarbleSimSlots.inc, MarbleReinsert.inc, run here), and the guard (ModemGuard.h) every message of iOS passes. The packets of the network
// interfaces are ModemIpa.cpp's, and so is the switch for the data port; the bridge's switches for calls and IMS stay off.
//
// Boot arguments: modem-sms=1 turns on iOS's text service, to receive; modem-sms-send=N also lets it send N texts for each start of the phone,
// the ones iOS sends by itself (to register the number for iMessage) included.
//
// Threads: everything runs on the modem's thread (ModemProbe.cpp), but for the publication of the bridge's IOKit services, once, on a thread
// of its own (registering classes waits for kext locks). Until that is done nothing else calls the bridge.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include "BoardClasses.h"
#include "ModemBaseband.h"
#include "ModemGuard.h"
#include "ModemIpa.h"
#include "QcomQrtr.h"
#include "QcomBaseband.h"
#include "QcomModem.h"
#include "XiguaBasebandControlContext.h"
#include "XiguaBasebandTx.h"
#include "XiguaModemUimPolicy.h"
#include "MarbleSimSlots.h"
#include "MarbleCellularService.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void coachz_baseband_static_init(void);
// The state the bridge shares with its owner. The first word of most is a switch: on are the subscriptions by SIM place (nas2), the
// owner's handling of the modem's reset (abp) and the network session's (wds: with it iOS cannot start data by itself; off with modem-data=2).
volatile uint32_t native_xigua_abp[24] = {1};
volatile int32_t native_xigua_auto[8];
volatile uint32_t native_xigua_data[24];
volatile uint32_t native_xigua_dds[24];
volatile int32_t native_xigua_ims[36];
volatile int32_t native_xigua_ims2[36];
volatile int32_t native_xigua_link[32];
volatile int32_t native_xigua_lte[8];
volatile int32_t native_xigua_nas[16];
volatile int32_t native_xigua_nas2[16] = {1};
volatile int32_t native_xigua_nas_routes[2][12];
volatile int32_t native_xigua_packets[20];
volatile int32_t native_xigua_pref[8];
volatile int32_t native_xigua_recheck[20];
volatile int32_t native_xigua_reinsert[20];
volatile int32_t native_xigua_service[28];
volatile uint32_t native_xigua_timers[16];
volatile int32_t native_xigua_uim[12];
volatile int32_t native_xigua_voice[40];
volatile int32_t native_xigua_voice2[40];
volatile uint32_t native_xigua_voice_events[12];
volatile uint32_t native_xigua_voice_events2[12];
volatile uint32_t native_xigua_wan[32];
volatile int32_t native_xigua_wds[32] = {1};
volatile int32_t native_radio_status[4][8];
volatile uint64_t marble_system_sleep[24];
}

namespace {
constexpr uint32_t kRadioPort = 0x4200, kPacketMost = 0x4400, kSlots = 128;
// The names MarbleSimSlots.inc and MarbleReinsert.inc use.
struct RadioPeer {uint32_t node, port; uint16_t txn; bool waiting;};
RadioPeer radioPeers[4];   // 0 DMS, 1 UIM
constexpr uint64_t xiguaEpoch = 1;
uint32_t gRemoteNode = QCOM_QRTR_NODE_BROADCAST, gTxCount;
volatile int32_t native_xigua_sim_slots[48] = {1};

struct Slot {uint8_t *data; uint32_t length, size;};
Slot gQueue[kSlots];
uint32_t gHead, gLocalNode, gLost, gMostQueued, gBusyUntil, gDue[2], gDeadline[2], gReport;
uint32_t gToModem, gFromModem;
int gReady, gStatus = 1;   // 1: not asked for
bool gFed, gAdmitted;
ModemGuard gGuard = {.asked_mode = -1};
unsigned gTexts;
const ModemServices *gServices;

uint64_t now64() {
    uint64_t ticks = 0, ns = 0;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000000;
}
uint32_t mft_ms() {return (uint32_t)now64();}

int qrtrEmit(uint32_t type, uint32_t local, uint32_t node, uint32_t port, const uint8_t *body, uint32_t length) {
    const uint32_t padded = (length + 3) & ~3u, size = QCOM_QRTR_HEADER + padded;
    if (size > kPacketMost || gTxCount == kSlots) {gLost++; return EAGAIN;}
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(size));
    if (!data) {gLost++; return ENOMEM;}
    const uint32_t header[8] = {1, type, gLocalNode, local, 0, length, node, port};
    memcpy(data, header, sizeof header);
    memcpy(data + QCOM_QRTR_HEADER, body, length);
    memset(data + QCOM_QRTR_HEADER + length, 0, padded - length);
    gQueue[(gHead + gTxCount++) % kSlots] = {data, size, size};
    if (gTxCount > gMostQueued) gMostQueued = gTxCount;
    gBusyUntil = mft_ms() + 200;
    return 0;
}

// Ask about the card now (MarbleReinsert.inc, after a card went in).
void queryRadio(bool) {gDue[1] = mft_ms();}

#include "MarbleSimSlots.inc"
#include "MarbleReinsert.inc"

// ---- the bridge's way to the modem ----
uint32_t serviceAt(uint32_t port) {
    for (uint32_t i = 0; gServices && i < gServices->count; ++i) if (gServices->service[i].port == port) return gServices->service[i].service;
    return 0;
}
void bridgeSend(uint32_t local, uint32_t node, uint32_t port, const void *message, uint32_t length) {
    uint8_t answer[MODEM_GUARD_ANSWER];
    gGuard.allow = (modem_ipa_sessions() ? MODEM_GUARD_SESSIONS : 0) | (modem_ipa_level() >= 2 ? MODEM_GUARD_ATTACH : 0) | (gTexts ? MODEM_GUARD_TEXTS : 0);
    if (const uint32_t n = modem_guard(&gGuard, serviceAt(port), static_cast<const uint8_t *>(message), length, answer)) {
        coachz_baseband_qrtr(local, node, port, answer, n);
        return;
    }
    if (!qrtrEmit(QCOM_QRTR_DATA, local, node, port, static_cast<const uint8_t *>(message), length)) gToModem++;
}
void bridgeGone(uint32_t local) {
    const uint32_t body[5] = {QCOM_QRTR_DEL_CLIENT, gLocalNode, local, 0, 0};
    qrtrEmit(QCOM_QRTR_DEL_CLIENT, QCOM_QRTR_PORT_CTRL, QCOM_QRTR_NODE_BROADCAST, QCOM_QRTR_PORT_CTRL,
             reinterpret_cast<const uint8_t *>(body), sizeof body);
}
void publish(void *, wait_result_t) {
    int status = (int)OSKextRegisterBoardClasses(g_kernel_kmod_info.name, coachz_baseband_static_init);
    if (!status) coachz_baseband_configure(bridgeSend, bridgeGone);
    gStatus = status;
    if (!status) __atomic_store_n(&gReady, 1, __ATOMIC_RELEASE);
    IOLog("modem: CommCenter bridge %d\n", status);
}

// ---- the questions of this file: the radio's mode and the card's state ----
void ask(unsigned i, uint32_t now) {
    static const uint8_t message[2] = {0x2d, 0x2f};
    RadioPeer &p = radioPeers[i];
    if (p.waiting) {
        if ((int32_t)(now - gDeadline[i]) < 0) return;
        p.waiting = false;
    }
    if (!p.port || (int32_t)(now - gDue[i]) < 0) return;
    if (!++p.txn) ++p.txn;
    const uint8_t request[7] = {0, (uint8_t)p.txn, (uint8_t)(p.txn >> 8), message[i], 0, 0, 0};
    if (qrtrEmit(QCOM_QRTR_DATA, kRadioPort + i, p.node, p.port, request, sizeof request)) return;
    native_radio_status[i][0] = native_radio_status[i][0] + 1;
    p.waiting = true;
    gDeadline[i] = now + 4000;
    gDue[i] = now + (i ? (ms.cards.readyMask ? 5000 : 1500) : 4000);
}
void answered(unsigned i, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length) {
    RadioPeer &p = radioPeers[i];
    if (!p.waiting || node != p.node || port != p.port) return;
    uint32_t value[5] = {};
    const int rc = marble_radio_decode(i, p.txn, data, length, value);
    if (rc == -2) return;
    p.waiting = false;
    volatile int32_t *s = native_radio_status[i];
    s[1] = s[1] + 1;
    s[2] = rc;
    if (rc) return;
    for (unsigned k = 0; k < 5; ++k) s[3 + k] = (int32_t)value[k];
    if (!i) return;
    QmStatus status = {};
    MarbleUsimView view = {};
    if (!marble_uim_view(data, length, &status, &view)) return;
    msSample(status);
    mrSample(status, view);
}
void server(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, bool there) {
    if (service == 2 || service == 11) {
        RadioPeer &p = radioPeers[service == 11];
        if (there) p = {node, port, p.txn, false};
        else if (p.port == port) p.port = 0;
    }
    if (there) coachz_baseband_new_server(service, instance, node, port);
    else coachz_baseband_del_server(service, node, port);
}
}  // namespace

// ---- what the bridge calls and this board does not have yet: calls, and network sessions of the bridge's own (packets: ModemIpa.cpp) ----
extern "C" void marble_cell_config_set(const MarbleCellConfig *) {}
extern "C" void marble_voice_demand(uint64_t) {}
extern "C" void marble_voice_occupied(bool) {}
extern "C" void marble_wan_publication(unsigned) {}

// ---- the modem's thread ----
bool modem_baseband_wanted() {return coachz_baseband_enabled() != 0;}
void modem_baseband_start(uint32_t local_node) {
    gLocalNode = local_node;
    if (modem_ipa_level() >= 2) native_xigua_wds[0] = 0;   // iOS may start network sessions
    PE_parse_boot_argn("modem-sms", &gTexts, sizeof gTexts);
    if (gTexts) PE_parse_boot_argn("modem-sms-send", &gGuard.sends, sizeof gGuard.sends);
    gStatus = 2;
    thread_t thread = nullptr;
    if (kernel_thread_start(publish, nullptr, &thread) != KERN_SUCCESS) {gStatus = -1; return;}
    thread_deallocate(thread);
}
void modem_baseband_packet(const uint8_t *packet, uint32_t length) {
    if (!gFed || length < QCOM_QRTR_HEADER) return;   // the services announced before are given in modem_baseband_poll
    uint32_t h[8], body[5];
    memcpy(h, packet, sizeof h);
    const uint32_t type = h[1], node = h[2], from = h[3], size = h[5], port = h[7];
    const uint8_t *data = packet + QCOM_QRTR_HEADER;
    if (h[0] != 1 || size > length - QCOM_QRTR_HEADER) return;
    if ((type == QCOM_QRTR_NEW_SERVER || type == QCOM_QRTR_DEL_SERVER) && size >= sizeof body) {
        memcpy(body, data, sizeof body);
        if (body[1]) server(body[1], body[2], body[3], body[4], type == QCOM_QRTR_NEW_SERVER);
        return;
    }
    if (type != QCOM_QRTR_DATA) return;
    gBusyUntil = mft_ms() + 200;
    if (port == kRadioPort || port == kRadioPort + 1) answered(port - kRadioPort, node, from, data, size);
    else if (port == kSimPort) {msReply(node, from, data, size); mrPhysical();}
    else if (port == kReinsertPort) mrReply(node, from, data, size);
    else {
        uint8_t answer[MODEM_GUARD_ANSWER];
        const uint32_t n = modem_guard_reply(&gGuard, serviceAt(from), data, size, answer);
        if (coachz_baseband_qrtr(port, node, from, n ? answer : data, n ? n : size)) gFromModem++;
    }
}
void modem_baseband_poll(const ModemServices *services, uint32_t node) {
    if (!__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) || node == QCOM_QRTR_NODE_BROADCAST) return;
    const uint32_t now = mft_ms();
    gServices = services;
    gRemoteNode = node;
    if (!gFed) {
        gFed = true;
        for (uint32_t i = 0; i < services->count; ++i) server(services->service[i].service, services->service[i].instance, node, services->service[i].port, true);
    }
    if (gTxCount > kSlots / 2) return;   // the bridge gives up to 32 at a time and has a queue of its own
    if (!gAdmitted && native_radio_status[0][1] && !native_radio_status[0][2]) {
        gAdmitted = true;
        xigua_baseband_control_context(xiguaEpoch, 1, 0);   // no end: the deadline is for boards where another owner may take over
    }
    ask(0, now);
    ask(1, now);
    msPoll();
    mrPoll();
    coachz_baseband_poll();
    if (now - gReport >= 30000) {
        gReport = now;
        coachz_baseband_report(now / 1000);
    }
}
const uint8_t *modem_baseband_next(uint32_t *length) {
    if (!gTxCount) return nullptr;
    *length = gQueue[gHead].length;
    return gQueue[gHead].data;
}
void modem_baseband_sent() {
    IOFreeData(gQueue[gHead].data, gQueue[gHead].size);
    gQueue[gHead].data = nullptr;
    gHead = (gHead + 1) % kSlots;
    gTxCount--;
}
uint32_t modem_baseband_wait() {
    if (!__atomic_load_n(&gReady, __ATOMIC_ACQUIRE)) return 100;
    return (int32_t)(mft_ms() - gBusyUntil) < 0 ? 2 : 10;
}
bool modem_baseband_mode_taken() {return gGuard.asked_mode >= 0;}

int modem_baseband_row(unsigned index, char *out, size_t cap) {
    if (gStatus == 1) return 0;
    const volatile int32_t *s = native_xigua_sim_slots, *r0 = native_xigua_nas_routes[0], *r1 = native_xigua_nas_routes[1];
    if (index == 0)
        return snprintf(out, cap, "[modem] iOS bridge %d admitted %d to modem %u from %u queued %u most %u lost %u | held back: texts %u (last %x) calls %u sim %u network %u "
                        "mode %u | radio mode asked %d", gStatus, gAdmitted, gToModem, gFromModem, gTxCount, gMostQueued, gLost, gGuard.texts, gGuard.last_text, gGuard.calls,
                        gGuard.sim, gGuard.network, gGuard.mode, gGuard.asked_mode);
    if (index == 1)
        return snprintf(out, cap, "[modem] iOS sim: asked %d answers %d timeouts %d error %d ready %x | place 1: %d/%d/%d state %d, place 2: %d/%d/%d state %d | routes %x %x | "
                        "network 1: %d %d %d, 2: %d %d %d", s[1], s[2], s[4], s[3], s[9], s[12], s[13], s[14], s[16], s[22], s[23], s[24], s[26], r0[0], r1[0],
                        native_xigua_nas[3], native_xigua_nas[7], native_xigua_nas[10], native_xigua_nas2[3], native_xigua_nas2[7], native_xigua_nas2[10]);
    if (index == 2)
        return snprintf(out, cap, "[modem] iOS may %x | sessions: started %u, held back %u, last error %u (%x) | attach settings: error %u | texts: %u sent, %u more",
                        gGuard.allow, gGuard.started, gGuard.sessions, gGuard.start_error, gGuard.start_reason, gGuard.attach_error, gGuard.sent, gGuard.sends);
    return 0;
}
