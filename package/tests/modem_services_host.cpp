// SPDX-License-Identifier: MIT
// ModemServices.c against router packets as a remote sends them, beside the router itself (QcomQrtr.c), and ModemProbe.cpp's check that the
// Wi-Fi module's DMA window is not in the modem's memory (modem_services.sh cuts it out).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "ModemServices.h"
extern "C" {
#include "QcomQrtr.h"
}
constexpr uint64_t kBase = 0x8ac00000, kSize = 0xe600000, kMetadata = 0x9db00000, kStorage = 0x9e000000, kStorageBytes = 0x280000;
namespace R {constexpr uint64_t kWifiWindow = 0xb0000000;}
static unsigned argWifi; static uint64_t argWindow; static bool haveWindow;
static void PE_parse_boot_argn(const char *name, void *to, size_t size) {
    if (!strcmp(name, "wifi")) memcpy(to, &argWifi, size);
    else if (haveWindow) memcpy(to, &argWindow, size);
}
#include "carveout.inc"
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; std::printf("modem services: FAILED line %d: %s\n", __LINE__, #x);}} while (0)
static ModemServices s;
static QcomQrtr q;
static unsigned sent;
static uint32_t lastType;
static int send(void *, const uint8_t *p, uint32_t n) {++sent; if (n > 128) ++failed; memcpy(&lastType, p + 4, 4); return 0;}
static void packet(uint32_t type, uint32_t service, uint32_t instance, uint32_t port, uint32_t cut = 0) {
    const uint32_t w[13] = {1, type, 0, 0xfffffffe, 0, 20, 1, 0xfffffffe, type, service, instance, 0, port};
    uint8_t bytes[sizeof w]; memcpy(bytes, w, sizeof w);
    uint8_t *exact = new uint8_t[sizeof w - cut];   // so that a read past the end shows
    memcpy(exact, bytes, sizeof w - cut);
    modem_services_packet(&s, exact, sizeof w - cut);
    qcom_qrtr_receive(&q, exact, sizeof w - cut);
    delete[] exact;
}
int main() {
    char row[400];
    qcom_qrtr_init(&q, 1, send, nullptr);
    qcom_qrtr_start(&q);
    CHECK(sent == 1 && lastType == QCOM_QRTR_HELLO);
    packet(QCOM_QRTR_HELLO, 0, 0, 0);
    CHECK(q.hello_received && q.remote_node == 0 && !s.count);
    packet(QCOM_QRTR_NEW_SERVER, 2, 1, 0x20); packet(QCOM_QRTR_NEW_SERVER, 3, 1, 0x21); packet(QCOM_QRTR_NEW_SERVER, 2, 1, 0x20);
    CHECK(s.count == 2);
    CHECK(modem_services_row(&s, 0, row, sizeof row) > 0 && !strcmp(row, "[modem] svc 2:1@20 3:1@21"));
    packet(QCOM_QRTR_NEW_LOOKUP, 14, 1, 0); packet(QCOM_QRTR_NEW_LOOKUP, 14, 1, 0); packet(QCOM_QRTR_NEW_LOOKUP, 0x40, 0x101, 0);
    CHECK(s.lookups == 2 && s.count == 2);
    CHECK(modem_services_row(&s, 1, row, sizeof row) > 0 && strstr(row, " e:1 40:101"));
    CHECK(modem_services_row(&s, 2, row, sizeof row) == 0 && modem_services_row(&s, 1000, row, sizeof row) == 0);
    packet(QCOM_QRTR_DEL_SERVER, 2, 1, 0x20); packet(QCOM_QRTR_DEL_SERVER, 9, 9, 9);
    CHECK(s.count == 1 && s.removed == 1 && s.service[0].service == 3);
    packet(QCOM_QRTR_NEW_SERVER, 7, 1, 1, 4); packet(QCOM_QRTR_NEW_SERVER, 7, 1, 1, 30);   // cut short: ignored
    CHECK(s.count == 1);
    for (uint32_t i = 0; i < 200; ++i) packet(QCOM_QRTR_NEW_SERVER, 0xffffff00u + i, 0xffffffffu, 0xffff0000u + i);
    CHECK(s.count == MODEM_SERVICES_MAX && s.dropped == 73);
    unsigned rows = 0, names = 0;
    for (; modem_services_row(&s, rows, row, sizeof row) > 0; ++rows) {
        CHECK(strlen(row) < sizeof row - 1);   // the longest entries still fit
        for (const char *c = row; *c; ++c) names += *c == '@';
    }
    CHECK(rows == 12 && names == MODEM_SERVICES_MAX && rows + 6 <= 20);   // BootLog.c asks for 20 at most
    CHECK(modem_services_row(&s, 0, row, 20) == 19 && strlen(row) == 19);
    // a packet that asks for the go-ahead gets it as Linux gives it: from the port it came to, to its sender, naming our end
    static uint8_t resume[64]; static uint32_t resumed;
    QcomQrtr q; qcom_qrtr_init(&q, 1, [](void *, const uint8_t *p, uint32_t n) {if (n <= sizeof resume) memcpy(resume, p, n); resumed = n; return 0;}, nullptr);
    const uint32_t asks[10] = {1, QCOM_QRTR_DATA, 0, 0x2c, 1, 8, 1, 0x4005, 0, 0}, gives[13] = {1, QCOM_QRTR_RESUME_TX, 1, 0x4005, 0, 20, 0, 0x2c, QCOM_QRTR_RESUME_TX, 1, 0x4005, 0, 0};
    CHECK(!qcom_qrtr_receive(&q, reinterpret_cast<const uint8_t *>(asks), sizeof asks) && resumed == sizeof gives && !memcmp(resume, gives, sizeof gives) && q.resumes_sent == 1);
    argWifi = 0; CHECK(!wifiHasTheCarveout());
    argWifi = 5; CHECK(!wifiHasTheCarveout());   // its own place
    haveWindow = true; argWindow = 0x90000000; CHECK(wifiHasTheCarveout());
    argWindow = 0x8a000000; CHECK(wifiHasTheCarveout());   // starts below, reaches in
    argWindow = 0x9db00000; CHECK(wifiHasTheCarveout());   // where the metadata goes
    argWindow = 0x9e200000; CHECK(wifiHasTheCarveout());   // the end of the storage's buffer
    argWindow = 0xc0000000; CHECK(!wifiHasTheCarveout());
    argWindow = 0; CHECK(!wifiHasTheCarveout());
    if (!failed) std::puts("modem services: ok");
    return failed != 0;
}
