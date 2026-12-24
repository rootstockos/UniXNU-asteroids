// SPDX-License-Identifier: MIT
// ModemGuard.c: what iOS's messages to the modem may not do (texts, calls, the card, the choice of networks, the radio's end), and that the
// others pass; and ModemRadio.c's choice of subscription when the SIM's place decides (by_place).
#include <stdio.h>
#include <string.h>
#include "ModemGuard.h"
#include "ModemRadio.h"
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; printf("modem guard: FAILED line %d: %s\n", __LINE__, #x);}} while (0)
enum {WDS = 1, DMS = 2, NAS = 3, WMS = 5, VOICE = 9, UIM = 11};
static ModemGuard g;
static uint8_t q[64], a[MODEM_GUARD_ANSWER];
// The guard's answer to a request with these fields: -1 it passes, else the error the client gets (0: told yes).
static int ask(uint32_t service, uint16_t message, const uint8_t *fields, uint32_t size) {
    const uint8_t head[7] = {0, 0x34, 0x12, (uint8_t)message, (uint8_t)(message >> 8), (uint8_t)size, 0};
    memcpy(q, head, 7);
    if (size) memcpy(q + 7, fields, size);
    memset(a, 0xee, sizeof a);
    const uint32_t n = modem_guard(&g, service, q, 7 + size, a);
    if (!n) return -1;
    CHECK(n == 14 && a[0] == 2 && a[1] == 0x34 && a[2] == 0x12 && a[3] == (uint8_t)message && a[4] == message >> 8);
    CHECK(a[5] == 7 && !a[6] && a[7] == 2 && a[8] == 4 && !a[9] && a[10] == (a[12] != 0) && !a[11] && !a[13]);
    return a[12];
}
// The modem's answer to a request, with a reason: what the client gets, as above.
static int told(uint16_t message, uint8_t error, uint32_t service) {
    const uint8_t r[21] = {2, 0x34, 0x12, (uint8_t)message, 0, 14, 0, 2, 4, 0, error != 0, 0, error, 0, 0x11, 4, 0, 6, 0, 33, 0};
    memset(a, 0xee, sizeof a);
    const uint32_t n = modem_guard_reply(&g, service, r, sizeof r, a);
    if (n) CHECK(n == 14 && a[0] == 2 && a[1] == 0x34 && a[2] == 0x12 && a[3] == (uint8_t)message && !a[4] && a[5] == 7 && a[7] == 2 && a[8] == 4);
    return n ? a[12] : -1;
}
static void sessions(void) {
    memset(&g, 0, sizeof g);
    CHECK(ask(WDS, 0x20, 0, 0) == 14 && ask(WDS, 0xc8, 0, 0) == 0 && g.sessions == 1 && g.network == 1 && !g.started);
    CHECK(ask(WDS, 0x21, 0, 0) == -1 && ask(WDS, 0x2d, 0, 0) == -1);
    g.allow = MODEM_GUARD_ATTACH;
    CHECK(ask(WDS, 0x20, 0, 0) == 14 && ask(WDS, 0xc8, 0, 0) == -1);
    g.allow |= MODEM_GUARD_SESSIONS;
    CHECK(ask(WDS, 0x20, 0, 0) == -1 && g.started == 1 && g.sessions == 2);
    g.allow = 0;   // the limit is reached
    CHECK(ask(WDS, 0x20, 0, 0) == 14 && g.started == 1);
    CHECK(told(0x20, 14, WDS) == -1 && g.start_error == 14 && g.start_reason == (6u << 16 | 33));
    CHECK(told(0x20, 0, WDS) == -1 && !g.start_error && !g.start_reason);
    CHECK(told(0xc8, 0, WDS) == -1 && !g.attach_error && told(0xc8, 48, WDS) == 0 && g.attach_error == 48);
    CHECK(told(0xc8, 48, NAS) == -1 && told(0x2d, 14, WDS) == -1 && modem_guard_reply(&g, WDS, a, 6, a) == 0);
    const uint8_t cut[10] = {2, 1, 0, 0x20, 0, 3, 0, 2, 9, 0};
    CHECK(!modem_guard_reply(&g, WDS, cut, sizeof cut, a) && g.start_error == 0xffff);
}
static void sending(void) {   // modem-sms, modem-sms-send
    memset(&g, 0, sizeof g);
    g.sends = 2;
    CHECK(ask(WMS, 0x5c, 0, 0) == 94 && ask(WMS, 0x5a, 0, 0) == 94 && ask(WMS, 0x20, 0, 0) == 94 && g.sends == 2);   // not allowed at all
    g.allow = MODEM_GUARD_TEXTS;
    CHECK(ask(WMS, 0x5c, 0, 0) == -1 && ask(WMS, 0x5a, 0, 0) == -1 && ask(WMS, 0x37, 0, 0) == -1 && ask(WMS, 0x5b, 0, 0) == 94);
    CHECK(ask(WMS, 0x42, 0, 0) == 94 && ask(WMS, 0x24, 0, 0) == 94 && ask(WMS, 0x100, 0, 0) == 94 && g.sends == 2);
    CHECK(ask(WMS, 0x20, 0, 0) == -1 && ask(WMS, 0x59, 0, 0) == -1 && ask(WMS, 0x20, 0, 0) == 94 && ask(WMS, 0x59, 0, 0) == 94 && g.sent == 2 && !g.sends);
    CHECK(ask(VOICE, 0x20, 0, 0) == 94);
}
static void texts(void) {
    static const uint16_t held[] = {0x20, 0x21, 0x24, 0x35, 0x42, 0x4f, 0x51, 0x59, 0x100}, pass[] = {0, 1, 0x1e, 0x22, 0x31, 0x32, 0x37, 0x47, 0x4c};
    for (unsigned i = 0; i < sizeof held / sizeof *held; ++i) CHECK(ask(WMS, held[i], 0, 0) == 94);
    CHECK(g.texts == sizeof held / sizeof *held && g.last_text == 0x100);
    for (unsigned i = 0; i < sizeof pass / sizeof *pass; ++i) CHECK(ask(WMS, pass[i], 0, 0) == -1);
}
static void calls_and_card(void) {
    static const uint16_t calls[] = {0x20, 0x33, 0x39, 0x3a, 0x43}, card[] = {0x22, 0x23, 0x25, 0x26, 0x27, 0x28, 0x29};
    for (unsigned i = 0; i < sizeof calls / sizeof *calls; ++i) CHECK(ask(VOICE, calls[i], 0, 0) == 94);
    for (unsigned i = 0; i < sizeof card / sizeof *card; ++i) CHECK(ask(UIM, card[i], 0, 0) == 94);
    CHECK(g.calls == 5 && g.sim == 7);
    CHECK(ask(VOICE, 3, 0, 0) == -1 && ask(UIM, 0x20, 0, 0) == -1 && ask(UIM, 0x2f, 0, 0) == -1);
}
static void network(void) {
    CHECK(ask(NAS, 0x33, 0, 0) == 0 && ask(WDS, 0xc8, 0, 0) == 0 && g.network == 2);
    CHECK(ask(NAS, 0x34, 0, 0) == -1 && ask(WDS, 0xa2, 0, 0) == -1);
}
static void mode(void) {
    static const uint8_t on[] = {1, 1, 0, 0}, low[] = {1, 1, 0, 1}, offline[] = {1, 1, 0, 2}, reset[] = {1, 1, 0, 4}, off[] = {1, 1, 0, 5}, cut[] = {1, 9, 0, 0};
    CHECK(ask(DMS, 0x2e, offline, 4) == 0 && ask(DMS, 0x2e, reset, 4) == 0 && ask(DMS, 0x2e, off, 4) == 0 && ask(DMS, 0x2e, cut, 4) == 0);
    CHECK(ask(DMS, 0x2e, 0, 0) == 0 && ask(DMS, 0x3a, 0, 0) == 94 && g.mode == 6 && g.asked_mode == -1);
    CHECK(ask(DMS, 0x2e, low, 4) == -1 && g.asked_mode == 1);
    CHECK(ask(DMS, 0x2e, on, 4) == -1 && g.asked_mode == 0);
}
static void not_requests(void) {
    ask(WMS, 0x20, 0, 0);
    CHECK(!modem_guard(&g, WMS, q, 3, a));
    q[0] = 2;
    CHECK(!modem_guard(&g, WMS, q, 7, a));
}
// The session asked for with the SIM in the second place: 0 the first subscription's, 2 the second's; -1 none asked.
static int session(int by_place) {
    static const uint8_t card[] = {0x10, 0x24, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 0, 3, 0, 1, 0, 0, 0, 0, 1, 2, 1, 0, 0, 0, 0, 1, 0xaa, 0, 2, 3, 10, 0, 0, 0};
    static ModemServices s;
    static ModemRadio r;
    uint8_t out[MODEM_RADIO_REQUEST];
    uint32_t port;
    s.count = 2;
    s.service[0].service = 2; s.service[0].port = 20;
    s.service[1].service = 11; s.service[1].port = 110;
    modem_radio_start(&r, 1);
    r.by_place = (uint8_t)by_place;
    for (uint32_t t = 5000; t < 40000; t += 100) {
        if (!modem_radio_next(&r, &s, t, out, &port)) continue;
        if (out[3] == 0x38) return out[7] == 1 && out[15] == 2 ? out[10] : -2;
        uint8_t reply[128] = {2, out[1], out[2], out[3], out[4], 0, 0, 2, 4, 0, 0, 0, 0, 0};
        uint32_t n = 14;
        if (out[3] == 0x2d) {const uint8_t m[] = {1, 1, 0, 1}; memcpy(reply + n, m, 4); n += 4;}
        if (out[3] == 0x2f) {memcpy(reply + n, card, sizeof card); n += sizeof card;}
        reply[5] = (uint8_t)(n - 7);
        modem_radio_answer(&r, t, reply, n);
    }
    return -1;
}
int main(void) {
    g.asked_mode = -1;
    texts(); sessions(); sending(); memset(&g, 0, sizeof g); g.asked_mode = -1; calls_and_card(); network(); mode(); not_requests();
    CHECK(session(0) == 0); CHECK(session(1) == 2);
    if (!failed) puts("modem guard: ok");
    return failed != 0;
}
