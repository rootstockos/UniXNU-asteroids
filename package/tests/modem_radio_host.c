// SPDX-License-Identifier: MIT
// ModemRadio.c against a modem that answers as the messages' public definitions say (libqmi), late, wrongly or not at all.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ModemRadio.h"
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; printf("modem radio: FAILED line %d: %s\n", __LINE__, #x);}} while (0)
static ModemRadio r; static ModemServices s;
static uint8_t q[MODEM_RADIO_REQUEST], a[300]; static uint32_t n, port, now, len;
static uint32_t next(void) {   // q keeps the last request
    uint8_t fresh[MODEM_RADIO_REQUEST];
    n = modem_radio_next(&r, &s, now, fresh, &port);
    if (n) memcpy(q, fresh, n);
    return n;
}
static uint32_t what(void) {return n ? q[3] : 0;}
static void begin(int error) {a[0] = 2; memcpy(a + 1, q + 1, 4); const uint8_t result[7] = {2, 4, 0, error != 0, 0, (uint8_t)error, 0}; memcpy(a + 7, result, 7); len = 14;}
static void field(uint8_t type, const void *v, uint32_t k) {a[len] = type; a[len + 1] = (uint8_t)k; a[len + 2] = 0; memcpy(a + len + 3, v, k); len += 3 + k;}
static void send(void) {a[5] = (uint8_t)(len - 7); a[6] = 0; uint8_t *exact = malloc(len); memcpy(exact, a, len); modem_radio_answer(&r, now, exact, len); free(exact);}
static uint8_t card[] = {0xff,0xff, 0xff,0xff, 0xff,0xff, 0xff,0xff, 2,  0, 0,0,0, 0, 0,  1, 3,3,10, 0, 1,  2, 7, 11,0,0,0, 4, 0xa0,0,0,1, 0, 2,3,10, 1,3,10};
static uint8_t mode = 5; static int refuse;
static void respond(void) {   // the modem
    static const uint8_t on_air[] = {1, 1, 1, 2, 2, 8, 12}, home[] = {0}, plmn[] = {230, 0, 1, 0, 3, 'A', 'B', 7}, lte[] = {0xc4, 0xf5, 0xa1, 0xff, 0x82, 0}, nr[] = {0x9c, 0xff, 0x46, 0};
    switch (q[3]) {
    case 0x2d: begin(0); field(1, &mode, 1); if (mode == 3) {const uint8_t why[2] = {4, 0}; field(0x10, why, 2);} field(0x11, "\0", 1); break;
    case 0x2f: begin(0); field(0x10, card, sizeof card); break;
    case 0x38: begin(0); memset(card, 0, 2); card[22] = 7; break;
    case 0x2e: begin(refuse ? 52 : 0); if (refuse) --refuse; else mode = q[10]; break;
    case 0x24: begin(0); field(1, on_air, 7); field(0x10, home, 1); field(0x12, plmn, 8); break;
    case 0x4f: begin(0); field(0x12, "\xb5", 1); field(0x14, lte, 6); field(0x17, nr, 4); break;
    case 0x25: begin(0); field(0x11, "123456789012345", 15); break;
    default: CHECK(0);
    }
    send();
}
int main(void) {
    static const uint32_t ids[4][3] = {{2, 1, 0x13}, {3, 1, 0x14}, {11, 1, 0x4b}, {9, 2, 0x3d}};
    s.count = 4; for (int i = 0; i < 4; ++i) {s.service[i].service = ids[i][0]; s.service[i].instance = ids[i][1]; s.service[i].port = ids[i][2];}
    // off: only questions, never a change
    modem_radio_start(&r, 0); CHECK(!next()); now = 5000;
    for (int i = 0; i < 200; ++i, now += 500) if (next()) {CHECK(n == 7 && what() != 0x2e && what() != 0x38); respond();}
    CHECK(r.mode == 5 && r.first_mode == 5 && r.reason == MODEM_RADIO_NONE && !r.restricted && r.imei == 15 && r.card == 1 && r.cards == 2 && r.app_type == 2 && r.app_state == 7 && r.pin_state == 2);
    CHECK(r.registration == 1 && r.circuit == 1 && r.packet == 1 && r.radio == 8 && !r.roaming && r.country == 230 && r.network == 1 && !strcmp(r.name, "AB"));
    CHECK(r.gsm == -75 && r.rsrp == -95 && r.rsrq == -11 && r.snr == 130 && r.rsrp5 == -100 && r.snr5 == 70 && !r.silent && r.answers == r.asked);
    // on: the order of the first round, the session with the card's place, refusals asked again
    now = 0; modem_radio_start(&r, 1); refuse = 2; now = 5000;
    CHECK(next() == 7 && what() == 0x2d && port == 0x13 && !next()); respond();
    CHECK(next() == 7 && what() == 0x2f && port == 0x4b); respond();
    CHECK(next() == 21 && what() == 0x38 && port == 0x4b && !memcmp(q + 7, "\1\2\0\0\1\x10\6\0\2\4\xa0\0\0\1", 14) && q[5] == 14); respond();
    unsigned sets = 0; uint32_t last = 0;
    for (int i = 0; i < 400; ++i, now += 100) if (next()) {
        CHECK(what() != 0x38);
        if (what() == 0x2e) {CHECK(n == 11 && !memcmp(q + 7, "\1\1\0\0", 4) && port == 0x13 && (!sets || now - last >= 5000)); ++sets; last = now;}
        respond();
    }
    CHECK(sets == 3 && !r.mode && r.on_tries == 3 && !r.error[3] && !r.provisioned && r.session_tries == 1);
    // a hardware restriction, a card without an application, no card: nothing to change
    modem_radio_start(&r, 1); now += 9000; r.due = now; CHECK(next() == 7 && what() == 0x2d); begin(0); field(1, "\3", 1); field(0x10, "\4\0", 2); field(0x11, "\1", 1); send(); CHECK(r.reason == 4 && r.restricted == 1);
    CHECK(next() && what() == 0x2f); begin(0); field(0x10, "\xff\xff\0\0\0\0\0\0\1\2\0\0\0\7\0", 15); send(); CHECK(r.card == MODEM_RADIO_NONE && r.card_state == 2 && r.card_error == 7 && !r.aid_length);
    CHECK(next() && what() == 0x24);
    // silence, answers to others, damaged ones
    CHECK(!next()); now += 7999; CHECK(!next()); now += 1; CHECK(next() && what() == 0x4f && r.silent == 1);
    begin(0); a[1] ^= 1; send(); CHECK(r.waiting); a[1] ^= 1; a[0] = 4; send(); CHECK(r.waiting); a[0] = 2; a[3] ^= 1; send(); CHECK(r.waiting); a[3] ^= 1; a[10] = 1; send(); CHECK(!r.waiting && r.error[5] == -1);
    for (uint32_t cut = 0; cut <= sizeof card; ++cut) {
        r.waiting = 2; begin(0); memcpy(a + 3, "\x2f\0", 2); a[1] = (uint8_t)r.transaction; a[2] = (uint8_t)(r.transaction >> 8); field(0x10, card, cut); send();
        CHECK(!r.waiting && (r.error[1] == 0) == (cut == sizeof card));
    }
    uint8_t big = card[27]; card[27] = 33; r.waiting = 2; begin(0); memcpy(a + 3, "\x2f\0", 2); field(0x10, card, sizeof card); send(); CHECK(r.error[1] == -1); card[27] = big;
    // no services: nothing asked
    s.count = 0; modem_radio_start(&r, 1); now += 9000; r.due = now; CHECK(!next());
    char row[400]; for (unsigned i = 0; i < 3; ++i) CHECK(modem_radio_row(&r, i, row, sizeof row) > 0 && modem_radio_row(&r, i, row, 9) == 8); CHECK(!modem_radio_row(&r, 3, row, sizeof row));
    printf("modem radio: %s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
