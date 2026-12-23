// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: the modem (MPSS) of the Nothing Phone (3a) (SM7635), started to see which services it offers. modem=1 surveys (reads only),
// modem=2 starts it and lists what it announces on the IPC router; without modem=N nothing here runs. No SIM and no data path (IPA), and the
// radio is put in low power as soon as the modem offers that. Its EFS partitions (IMEI, calibration) are read once into memory and served
// from there (ModemStorage.c): what the modem writes is lost at the restart, and nothing here can write to flash.
//
// Facts: the stock 3a devicetree (remoteproc-mss@04080000 "qcom,volcano-modem-pas", qcom,smp2p-modem) and Nothing's kernel
// (android_kernel_msm-6.1_nothing_sm7635, qcom_q6v5_pas.c volcano_mpss_resource): PAS id 4, modem.mdt into mpss_mem 0x8ac00000 + 0xe600000,
// no devicetree image and no memory assignment, the metadata below 4 GiB (dma_phys_below_32b, which the DSP and the WPSS do not have);
// supplies cx.lvl and mss.lvl (the devicetree calls it mx) at level 384 until handover; AOSS load_state "modem"; SMP2P items 435 (in) and
// 428 (out), remote pid 1, IPCC client 2; crash reason SMEM item 421; the GLINK edge's IPCRTR.
//
// The modem's carveout is its alone once it runs: when wifi-dma-pa puts the Wi-Fi module's DMA window there (wifi=5), the modem is not
// started.
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" {
#include "QcomGlink.h"
#include "QcomQrtr.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
}
#include "AsteroidsRemote.h"
#include "ModemServices.h"
#include "ModemStorage.h"
extern "C" int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks) __attribute__((weak_import));
extern "C" int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst) __attribute__((weak_import));

namespace {
namespace R = asteroids_remote;
enum Stage {StSurveyed = 1, StSmp2p = 2, StRails = 3, StLoadState = 4, StStarted = 5, StReady = 6, StGlink = 7, StChannel = 8, StHello = 9,
            StServices = 10, StStorage = 11};
constexpr uint64_t kBase = 0x8ac00000, kSize = 0xe600000;
// The compute DSP's carveout (cdsp_region 0x9db00000 + 15 MiB): nothing here starts that DSP. Holds the metadata.
constexpr uint64_t kMetadata = 0x9db00000;
// In the same carveout: the lists of the sharing call, and the buffer shared with the modem for its storage (as large as the stock
// devicetree's qcom,rmtfs_sharedmem, which has no fixed address).
constexpr uint64_t kShareTable = 0x9dc00000, kStorage = 0x9e000000;
constexpr uint32_t kStorageBytes = 0x280000, kPartitionMost = 8u << 20;
constexpr uint32_t kPortStorage = 0x4002, kPortLocator = 0x4003, kPortFiles = 0x4004, kPortRadio = 0x4005;
constexpr uint32_t kPas = 4, kRemotePid = 1, kIpcc = R::kIpccModem, kItemIn = 435, kItemOut = 428, kItemCrash = 421;
constexpr uint32_t kItemGlinkDesc = 478, kItemGlinkTx = 479, kItemGlinkRx = 480, kGlinkFifo = 0x4000;
constexpr uint32_t kSignalGlink = 0, kSignalSmp2p = 2;
constexpr uint32_t kFatal = 1u << 0, kReady = 1u << 1, kHandover = 1u << 2;
constexpr uint32_t kLevelMost = 0xffffffffu, kIntentSize = 0x4400, kIntents = 6;
constexpr unsigned kQueue = 16, kPacket = 320;   // the longest: the service locator's answers

constexpr uint32_t kUnknown = 0xffff;
// On the heap: the kernel's __DATA is tight.
struct Modem {
    int32_t stage, error, items, kib, scm, ready_ms, fatal_ms, refused;
    uint32_t slave, events, rails;
    uint64_t began;
    bool have_part, running, handed_over, glink_started;
    QcomSmemPartition part;
    QcomSmp2p p2p;
    QcomGlink glink;
    QcomGlinkChannel *channel;
    QcomQrtr qrtr;
    ModemServices services;
    struct {uint32_t length; uint8_t data[kPacket];} queue[kQueue];
    unsigned head, count;
    char crash[160];
    ModemStorage storage;
    ModemFiles files;
    int32_t share, locator, radio_set;   // radio_set: 1 asked, 2 done, or minus the error
    uint32_t radio_before, radio_after;  // the modes read (kUnknown: none)
    uint8_t *intents;   // kIntentSize * kIntents bytes of receive buffers
};
Modem *gModem;

void fail(int step, int error) {gModem->error = error; gModem->stage = -step;}
void reached(int stage) {if (gModem->stage >= 0 && gModem->stage < stage) gModem->stage = stage;}
int32_t sinceStart() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - gModem->began, &ns);
    return (int32_t)(ns / 1000000);
}
volatile uint8_t *item(uint16_t id, uint32_t *size) {return gModem->have_part ? R::item(gModem->part, id, size) : nullptr;}
void kickSmp2p() {R::ring(kIpcc, kSignalSmp2p);}
void kickGlink(void *) {R::ring(kIpcc, kSignalGlink);}

void readCrashReason() {
    const QcomSmem &smem = R::smem();
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    const bool shared = gModem->have_part && !qcom_smem_find(&smem, &gModem->part, kItemCrash, &at, &size) && size;
    if (!shared && (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
                    qcom_smem_find(&smem, &global, kItemCrash, &at, &size)))
        return;
    size_t n = 0;
    for (; n < sizeof gModem->crash - 1 && n < size; ++n) {
        const char c = (char)smem.base[at + n];
        if (!c) break;
        gModem->crash[n] = c >= 32 && c < 127 ? c : '.';
    }
    gModem->crash[n] = 0;
}

void survey() {
    gModem->have_part = !qcom_smem_partition(&R::smem(), QCOM_SMEM_HOST_APPS, kRemotePid, &gModem->part);
    if (gModem->have_part) {
        gModem->items = 1 << 8;
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) gModem->items |= 1 << i;
    }
    if (volatile uint8_t *in = item(kItemIn, nullptr)) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) gModem->slave = qcom_smp2p_in_value(&view, index);
    }
    readCrashReason();
}

// ---- the router: this side's services, and one question to the modem's ----
int routerSend(void *, const uint8_t *packet, uint32_t length) {
    Modem &m = *gModem;
    if (!length || length > kPacket || m.count == kQueue) {m.refused++; return -1;}
    auto &p = m.queue[(m.head + m.count) % kQueue];
    memcpy(p.data, packet, length);
    p.length = length;
    m.count++;
    return 0;
}
void channelState(void *, QcomGlinkChannel *, int up) {
    if (!up) return;
    reached(StChannel);
    Modem &m = *gModem;
    m.qrtr.hello_sent = m.qrtr.hello_received = 0;
    m.qrtr.remote_count = 0;
    m.qrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
    qcom_qrtr_start(&m.qrtr);
}
void storageReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    uint8_t out[MODEM_STORAGE_ANSWER];
    if (const uint32_t n = modem_storage_answer(&gModem->storage, data, length, out)) qcom_qrtr_send_data(q, port, node, from, out, n);
}
void filesReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    uint8_t out[32];
    if (const uint32_t n = modem_files_answer(&gModem->files, data, length, out)) qcom_qrtr_send_data(q, port, node, from, out, n);
}
// The domains of the phone's own lists (image/*.jsn of its modem partition).
void locatorReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from, const uint8_t *data, uint32_t length) {
    static const char *const gps[] = {"gps/gps_service", nullptr}, *const audio[] = {"avs/audio", nullptr};
    static const QcomPdDomain domains[] = {{"msm/modem/root_pd", 180, gps}, {"msm/adsp/root_pd", 74, nullptr}, {"msm/adsp/audio_pd", 74, audio},
                                           {"msm/adsp/sensor_pd", 74, nullptr}, {"msm/adsp/charger_pd", 74, nullptr}};
    uint8_t out[kPacket - QCOM_QRTR_HEADER];
    const uint32_t n = qcom_servloc_answer(domains, sizeof domains / sizeof domains[0], data, length, out, sizeof out);
    if (n && !qcom_qrtr_send_data(q, port, node, from, out, n)) gModem->locator++;
}
void askRadio(bool set, uint16_t transaction) {
    Modem &m = *gModem;
    uint8_t out[16];
    for (uint32_t i = 0; i < m.services.count; ++i) {
        if (m.services.service[i].service != MODEM_DMS_SERVICE) continue;
        qcom_qrtr_send_data(&m.qrtr, kPortRadio, m.qrtr.remote_node, m.services.service[i].port, out, modem_radio_request(set, transaction, out));
        if (set) m.radio_set = 1;
        return;
    }
}
void radioReceive(const uint8_t *packet, uint32_t length) {
    uint32_t type, size, port;
    if (length < QCOM_QRTR_HEADER) return;
    memcpy(&type, packet + 4, 4); memcpy(&size, packet + 20, 4); memcpy(&port, packet + 28, 4);
    if (type != QCOM_QRTR_DATA || port != kPortRadio || size > length - QCOM_QRTR_HEADER) return;
    Modem &m = *gModem;
    uint16_t transaction = 0;
    uint32_t mode = kUnknown;
    const int rc = modem_radio_answer(packet + QCOM_QRTR_HEADER, size, &transaction, &mode);
    if (transaction == 1) m.radio_before = mode;
    if (transaction == 3) m.radio_after = mode;
    if (transaction == 2) {m.radio_set = rc ? -rc : 2; askRadio(false, 3);}
}
void channelReceive(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    modem_services_packet(&gModem->services, data, length);
    qcom_qrtr_receive(&gModem->qrtr, data, length);
    radioReceive(data, length);
    if (!gModem->radio_set) {askRadio(false, 1); askRadio(true, 2);}   // once, when the service is there
    if (gModem->qrtr.hello_received) reached(StHello);
    if (gModem->services.count) reached(StServices);
}

void stop() {
    R::pasShutdown(kPas);
    gModem->running = gModem->glink_started = false;
    R::qmp("{class: image, res: load_state, name: modem, val: off}");
}
void serviceSmp2p() {
    Modem &m = *gModem;
    if (!m.p2p.in) {
        volatile uint8_t *in = item(kItemIn, nullptr);
        if (!in) return;
        m.p2p.in = reinterpret_cast<volatile uint32_t *>(in);
    }
    uint32_t value = 0, changed = 0;
    if (qcom_smp2p_service(&m.p2p, "slave-kernel", &value, &changed)) kickSmp2p();
    m.slave = value;
    if ((value & kHandover) && !m.handed_over) {
        m.handed_over = true;
    }
}
void serviceGlink() {
    Modem &m = *gModem;
    if (!m.glink_started) return;
    if (!m.glink.rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size)) qcom_glink_set_rx(&m.glink, rx, size);
    }
    qcom_glink_poll(&m.glink);
    while (m.count && m.channel->up && qcom_glink_send(&m.glink, m.channel, m.queue[m.head].data, m.queue[m.head].length) == QcomGlinkOk) {
        m.head = (m.head + 1) % kQueue;
        m.count--;
    }
    if (m.glink.version_agreed) reached(StGlink);
}

bool wifiHasTheCarveout() {
    unsigned wifi = 0;
    uint64_t window = R::kWifiWindow;
    PE_parse_boot_argn("wifi", &wifi, sizeof wifi);
    PE_parse_boot_argn("wifi-dma-pa", &window, sizeof window);
    constexpr uint64_t most = 256ull << 20;   // the largest window wifi-dma allows
    return wifi >= 5 && ((window + most > kBase && window < kBase + kSize) ||
                         (window + most > kMetadata && window < kStorage + kStorageBytes));   // the metadata to the storage's buffer
}
// Copies of the modem's partitions, and the buffer they go through. Reads only.
int loadStorage() {
    Modem &m = *gModem;
    if (!native_ufs_part_find || !native_ufs_part_read) return -6;
    for (unsigned i = 0; i < MODEM_STORAGE_FILES; ++i) {
        uint32_t lun = 0;
        uint64_t first = 0, blocks = 0;
        if (!native_ufs_part_find(modem_storage_partition[i], &lun, &first, &blocks) || !blocks || blocks > kPartitionMost / 4096) return -2;
        const uint32_t bytes = (uint32_t)blocks * 4096;
        uint8_t *copy = static_cast<uint8_t *>(IOMallocData(bytes));
        if (!copy) return -12;
        if (!native_ufs_part_read(lun, first, (uint32_t)blocks, copy)) {IOFreeData(copy, bytes); return -5;}
        m.storage.file[i].data = copy;
        m.storage.file[i].bytes = bytes;
    }
    m.storage.shared = R::shareWithModem(kStorage, kStorageBytes, kShareTable, &m.share);
    m.storage.shared_pa = kStorage;
    m.storage.shared_bytes = kStorageBytes;
    if (!m.storage.shared) return -1;
    if (qcom_qrtr_add_service(&m.qrtr, MODEM_RMTFS_SERVICE, 1, kPortStorage, storageReceive, nullptr) ||
        qcom_qrtr_add_service(&m.qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kPortLocator, locatorReceive, nullptr) ||
        qcom_qrtr_add_service(&m.qrtr, MODEM_TFTP_SERVICE, 1, kPortFiles, filesReceive, nullptr)) return -28;
    return 0;
}
void start() {
    Modem &m = *gModem;
    if (wifiHasTheCarveout()) {fail(StSmp2p, -16); return;}
    if (m.slave) {fail(StSmp2p, -114); return;}   // running already: left alone
    if (!m.have_part) {fail(StSmp2p, -2); return;}
    int rc = loadStorage();
    if (rc) {fail(StStorage, rc); return;}
    rc = R::allocItem(m.part, kItemOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *out = rc ? nullptr : item(kItemOut, nullptr);
    if (!out) {fail(StSmp2p, rc ? rc : -2); return;}
    qcom_smp2p_init_out(&m.p2p, reinterpret_cast<volatile uint32_t *>(out), 0, kRemotePid);
    qcom_smp2p_add_entry(&m.p2p, "master-kernel");
    R::enableDoorbell(kIpcc, kSignalSmp2p);
    R::enableDoorbell(kIpcc, kSignalGlink);
    m.running = true;
    kickSmp2p();
    reached(StSmp2p);

    // The most, as Linux's qcom_q6v5_pas.c asks for; mx with cx, which does not run above it. This probe never lowers them again: others use
    // cx and mx, and the phone restarts after it.
    R::holdRails(kLevelMost);
    static const char *const rail[2] = {"mx.lvl", "mss.lvl"};
    for (unsigned i = 0; !rc && i < 2; ++i) {
        bool seen = false;
        for (unsigned tries = 0; !rc && !seen && tries < 5; ++tries) {
            rc = R::voteRails("cx.lvl", rail[i], kLevelMost, kLevelMost, &seen);
            m.rails += 0x10;   // the log's: requests made, and which completed
        }
        if (seen) m.rails |= 1u << i;
    }
    if (!rc && (m.rails & 3) != 3) rc = -60;
    if (rc) {m.running = false; fail(StRails, rc); return;}
    reached(StRails);
    if ((rc = R::qmp("{class: image, res: load_state, name: modem, val: on}"))) {
        m.running = false;
        fail(StLoadState, rc);
        return;
    }
    reached(StLoadState);
    IOLog("modem: loading\n");
    m.began = mach_absolute_time();
    rc = R::pasBoot("modem:modem", kPas, kBase, kSize, &m.kib, &m.scm, kMetadata);
    IOLog("modem: started %d (%d KiB, scm %d) after %d ms\n", rc, m.kib, m.scm, sinceStart());
    if (rc) {stop(); fail(StStarted, rc); return;}
    reached(StStarted);
    m.began = mach_absolute_time();
    const bool ready = R::waitUntil(10000, [](void *) {return (gModem->slave & (kReady | kFatal)) != 0;}, nullptr);
    m.ready_ms = sinceStart();
    if (!ready || (m.slave & kFatal)) {readCrashReason(); stop(); fail(StReady, ready ? -5 : -60); return;}
    reached(StReady);

    rc = R::allocItem(m.part, kItemGlinkDesc, 32);
    if (!rc) rc = R::allocItem(m.part, kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, nullptr), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || !txf) {stop(); fail(StGlink, rc ? rc : -2); return;}
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = {&d[1], &d[0], txf, size}, rx = {&d[3], &d[2], nullptr, 0};
    qcom_glink_init(&m.glink, tx, rx, kickGlink, nullptr);
    static const QcomGlinkClient client = {channelState, channelReceive};
    m.channel = qcom_glink_channel(&m.glink, "IPCRTR", kIntentSize, kIntents, m.intents, &client, nullptr, 0);
    if (!m.channel) {stop(); fail(StGlink, -12); return;}
    m.glink_started = true;
    serviceGlink();
}
}  // namespace

// On the ADSP thread, once, after the DSP and the WPSS are up.
extern "C" void asteroids_modem_run(void) {
    unsigned mode = 0;
    PE_parse_boot_argn("modem", &mode, sizeof mode);
    if (!mode || gModem) return;
    Modem *m = IOMallocType(Modem);
    __atomic_store_n(&gModem, m, __ATOMIC_RELEASE);
    survey();
    reached(StSurveyed);
    if (mode < 2) return;
    m->intents = static_cast<uint8_t *>(IOMallocData(kIntentSize * kIntents));
    if (!m->intents) {fail(StSmp2p, -12); return;}
    m->radio_before = m->radio_after = kUnknown;
    qcom_qrtr_init(&m->qrtr, 1, routerSend, nullptr);
    start();
}
// On the ADSP thread, for each doorbell of the modem.
extern "C" void asteroids_modem_service(void) {
    Modem *m = gModem;
    if (!m || !m->running) return;
    m->events++;
    serviceSmp2p();
    if ((m->slave & kFatal) && m->stage >= StReady) {
        m->fatal_ms = sinceStart();
        readCrashReason();
        IOLog("modem: fatal after %d ms: %s\n", m->fatal_ms, m->crash);
        stop();
        return;
    }
    serviceGlink();
}
extern "C" int asteroids_modem_pending(void) {return gModem && gModem->running && gModem->count != 0;}

// The log's rows (BootLog.c): row index into out, 0 past the last one.
extern "C" int asteroids_modem_row(unsigned index, char *out, size_t cap) {
    const Modem *m = __atomic_load_n(&gModem, __ATOMIC_ACQUIRE);
    if (!m) return 0;
    if (index == 0)
        return snprintf(out, cap, "[modem] st=%d err=%d rails=%x slave=%x items=%x fw=%dK scm=%d rdy=%dms fatal=%dms ev=%u glink=%u/%u ch=%u broken=%u "
                        "qrtr=%u bad=%u node=%x svcs=%u refused=%d", m->stage, m->error, m->rails, m->slave, m->items, m->kib, m->scm, m->ready_ms, m->fatal_ms,
                        m->events, m->glink.rx_messages, m->glink.tx_messages, m->channel ? m->channel->up : 0, m->glink.broken,
                        m->qrtr.rx_packets, m->qrtr.rx_bad, m->qrtr.remote_node, m->services.count, m->refused);
    if (index == 1) return snprintf(out, cap, "[modem] crash: %s", m->crash[0] ? m->crash : "none");
    if (index == 2) return snprintf(out, cap, "[modem] other channels: %s", m->glink.unknown_names);
    if (index == 3) {
        const ModemStorage &s = m->storage;
        int at = snprintf(out, cap, "[modem] storage share=%x asked %u refused %u past end %u last %u not known '%s' (opened/read/written):", m->share,
                          s.requests, s.refused, s.past_end, s.last_message, s.unknown);
        for (unsigned i = 0; i < MODEM_STORAGE_FILES && at > 0 && (size_t)at < cap; ++i)
            at += snprintf(out + at, cap - at, " %s %u/%u/%u", modem_storage_partition[i], s.file[i].opened, s.file[i].read, s.file[i].written);
        return at;
    }
    if (index == 4) {
        int at = snprintf(out, cap, "[modem] locator %d, files asked %u, offered %u:", m->locator, m->files.reads, m->files.writes);
        for (unsigned i = 0; i < MODEM_TFTP_NAMES && at > 0 && (size_t)at < cap; ++i) at += snprintf(out + at, cap - at, " %s", m->files.name[i]);
        return at;
    }
    if (index == 5) return snprintf(out, cap, "[modem] radio mode %x, low power %d, then %x", m->radio_before, m->radio_set, m->radio_after);
    return modem_services_row(&m->services, index - 6, out, cap);
}
