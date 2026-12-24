/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Message layouts: libqmi's data/qmi-service-{dms,uim,nas}.json (used as documentation). The answers are untrusted and bounds checked. */
#include "ModemRadio.h"
#include "QcomQrtr.h"
#ifdef KERNEL
#include <IOKit/IOLib.h>
#else
#include <stdio.h>
#endif
#include <string.h>

enum {MODE, CARD, SESSION, SWITCH_ON, NETWORK, SIGNAL, IDENTITY};
static const struct {uint8_t service; uint16_t message;} question[MODEM_RADIO_QUESTIONS] = {
    {2, 0x2d}, {11, 0x2f}, {11, 0x38}, {2, 0x2e}, {3, 0x24}, {3, 0x4f}, {2, 0x25}};
enum {FIRST = 5000, WAIT = 8000, ROUND = 3000, AGAIN = 5000, TRIES = 12, NO_VALUE = -32768};

static uint32_t le16(const uint8_t *p) {return p[0] | (uint32_t)p[1] << 8;}
static int32_t s16(const uint8_t *p) {return (int16_t)le16(p);}

void modem_radio_start(ModemRadio *r, int online)
{
    memset(r, 0, sizeof *r);
    r->online = online != 0;
    r->due = FIRST;
    for (unsigned i = 0; i < MODEM_RADIO_QUESTIONS; ++i) r->error[i] = -2;
    r->mode = r->first_mode = r->reason = r->restricted = r->imei = MODEM_RADIO_NONE;
    r->cards = r->card = r->card_state = r->card_error = r->app_type = r->app_state = r->pin_state = r->provisioned = MODEM_RADIO_NONE;
    r->registration = r->circuit = r->packet = r->radio = r->roaming = MODEM_RADIO_NONE;
    for (unsigned i = 0; i < TRIES; ++i) r->on_error[i] = -2;
    r->gsm = r->rsrp = r->rsrq = r->snr = r->rsrp5 = r->snr5 = NO_VALUE;
}

static int wanted(const ModemRadio *r, unsigned step, uint32_t now)
{
    switch (step) {
    /* The SIM's application (2: USIM) is there and no session uses it. */
    case SESSION: return r->online && !r->error[CARD] && r->provisioned == 0xffffu && r->card != MODEM_RADIO_NONE && r->aid_length && r->session_tries < 3u;
    /* 5 is what the modem starts in. A mode with a hardware restriction is not one to leave. */
    case SWITCH_ON: return r->online && !r->error[MODE] && r->mode && r->restricted != 1u && r->on_tries < TRIES && (!r->on_tries || now - r->on_at >= AGAIN);
    case IDENTITY: return r->error[IDENTITY] == -2;
    default: return 1;
    }
}

void modem_radio_leave_mode(ModemRadio *r) {if (r->on_tries < TRIES) r->on_tries = TRIES;}
/* 2: the second subscription's (primary would be 0) */
static uint8_t session_of(const ModemRadio *r, uint32_t card) {return r->by_place && card == 1u ? 2 : 0;}

uint32_t modem_radio_next(ModemRadio *r, const ModemServices *s, uint32_t now, uint8_t *out, uint32_t *port)
{
    if (r->waiting) {
        if (now - r->sent < WAIT) return 0;
        r->silent++;
        r->waiting = 0;
    }
    if ((int32_t)(now - r->due) < 0) return 0;
    for (; r->step < MODEM_RADIO_QUESTIONS; r->step++) {
        if (!wanted(r, r->step, now)) continue;
        uint32_t i = 0;
        while (i < s->count && s->service[i].service != question[r->step].service) ++i;
        if (i == s->count) continue;
        uint8_t *p = out + QCOM_QMI_HEADER;
        if (r->step == SESSION) {
            *p++ = 1; *p++ = 2; *p++ = 0; *p++ = session_of(r, r->card); *p++ = 1;   /* that subscription's session, on */
            *p++ = 0x10; *p++ = (uint8_t)(r->aid_length + 2u); *p++ = 0; *p++ = (uint8_t)(r->card + 1u); *p++ = r->aid_length;
            memcpy(p, r->aid, r->aid_length);
            p += r->aid_length;
            r->session_tries++;
        } else if (r->step == SWITCH_ON) {
            *p++ = 1; *p++ = 1; *p++ = 0; *p++ = 0;   /* mode 0: on */
            r->on_tries++;
            r->on_at = now;
        }
        const uint32_t length = (uint32_t)(p - out) - QCOM_QMI_HEADER;
        if (!++r->transaction) ++r->transaction;
        out[0] = QCOM_QMI_REQUEST;
        out[1] = (uint8_t)r->transaction; out[2] = (uint8_t)(r->transaction >> 8);
        out[3] = (uint8_t)question[r->step].message; out[4] = (uint8_t)(question[r->step].message >> 8);
        out[5] = (uint8_t)length; out[6] = 0;
        *port = s->service[i].port;
        r->waiting = (uint8_t)(r->step + 1u);
        r->step++;
        r->sent = now;
        r->asked++;
        return (uint32_t)(p - out);
    }
    r->step = 0;
    r->due = now + ROUND;
    return 0;
}

static int read_card(ModemRadio *r, const uint8_t *v, uint32_t n)
{
    /* four provisioning indexes, then each card: state, two PIN bytes and a count, error, applications */
    if (!v || n < 9u) return -1;
    uint32_t at = 9, card = MODEM_RADIO_NONE, state = MODEM_RADIO_NONE, error = MODEM_RADIO_NONE, type = MODEM_RADIO_NONE, app = MODEM_RADIO_NONE, pin = MODEM_RADIO_NONE;
    uint8_t aid[32] = {0}, aid_length = 0;
    for (uint32_t c = 0; c < v[8]; ++c) {
        if (n - at < 6u) return -1;
        const int mine = card == MODEM_RADIO_NONE && v[at] == 1u;
        if (mine) {card = c; state = v[at]; error = v[at + 4];}
        else if (!c) {state = v[at]; error = v[at + 4];}   /* with no card at all: what the first place says */
        const uint32_t apps = v[at + 5];
        if (c < 2u) {r->place[c][0] = v[at]; r->place[c][1] = v[at + 4]; r->place[c][2] = v[at + 5];}
        at += 6;
        for (uint32_t a = 0; a < apps; ++a) {
            if (n - at < 7u || v[at + 6] > sizeof aid || n - at < 14u + v[at + 6]) return -1;
            const uint8_t *e = v + at;
            if (mine && (e[0] == 1u || e[0] == 2u) && (type == MODEM_RADIO_NONE || e[0] > type)) {   /* SIM or USIM, the latter if both */
                type = e[0]; app = e[1]; aid_length = e[6];
                memcpy(aid, e + 7, aid_length);
                pin = e[7 + aid_length + 1];
            }
            at += 14u + v[at + 6];
        }
    }
    r->provisioned = le16(v + 2u * session_of(r, card));   /* two bytes for each kind of session */
    r->cards = v[8]; r->card = card; r->card_state = state; r->card_error = error;
    r->app_type = type; r->app_state = app; r->pin_state = pin;
    memcpy(r->aid, aid, sizeof aid);
    r->aid_length = aid_length;
    return 0;
}
static int read_network(ModemRadio *r, const QcomQmiMessage *m)
{
    uint32_t n = 0;
    const uint8_t *v = qcom_qmi_tlv(m, 1, &n);
    if (!v || n < 5u || v[4] > n - 5u) return -1;
    r->registration = v[0]; r->circuit = v[1]; r->packet = v[2]; r->radio = v[4] ? v[5] : 0;
    v = qcom_qmi_tlv(m, 0x10, &n);
    r->roaming = v && n ? v[0] : MODEM_RADIO_NONE;
    v = qcom_qmi_tlv(m, 0x12, &n);
    if (v && n >= 5u && v[4] <= n - 5u) {
        uint32_t k = 0;
        r->country = le16(v); r->network = le16(v + 2);
        for (uint32_t i = 0; i < v[4] && k < sizeof r->name - 1; ++i) if (v[5 + i] >= 32 && v[5 + i] < 127) r->name[k++] = (char)v[5 + i];
        r->name[k] = 0;
    }
    return 0;
}
static void read_signal(ModemRadio *r, const QcomQmiMessage *m)
{
    uint32_t n = 0;
    const uint8_t *v = qcom_qmi_tlv(m, 0x12, &n);   /* GSM: rssi */
    r->gsm = v && n == 1u ? (int8_t)v[0] : NO_VALUE;
    v = qcom_qmi_tlv(m, 0x14, &n);                  /* LTE: rssi, rsrq, rsrp, snr */
    const int lte = v && n == 6u;
    r->rsrq = lte ? (int8_t)v[1] : NO_VALUE; r->rsrp = lte ? s16(v + 2) : NO_VALUE; r->snr = lte ? s16(v + 4) : NO_VALUE;
    v = qcom_qmi_tlv(m, 0x17, &n);                  /* 5G: rsrp, snr */
    const int nr = v && n >= 4u;
    r->rsrp5 = nr ? s16(v) : NO_VALUE; r->snr5 = nr ? s16(v + 2) : NO_VALUE;
}

void modem_radio_answer(ModemRadio *r, uint32_t now, const uint8_t *data, uint32_t length)
{
    QcomQmiMessage m;
    uint32_t n = 0;
    if (!r->waiting || qcom_qmi_parse(data, length, &m) || m.type != QCOM_QMI_RESPONSE || m.transaction != r->transaction) return;
    const unsigned step = r->waiting - 1u;
    if (m.message != question[step].message) return;
    r->waiting = 0;
    r->answers++;
    const uint8_t *v = qcom_qmi_tlv(&m, 2, &n);
    int error = !v || n != 4u ? -1 : le16(v) ? (le16(v + 2) ? (int)le16(v + 2) : -1) : 0;
    if (!error) switch (step) {
    case MODE:
        v = qcom_qmi_tlv(&m, 1, &n);
        if (!v || n != 1u) {error = -1; break;}
        r->mode = v[0];
        if (r->first_mode == MODEM_RADIO_NONE) r->first_mode = r->mode;
        v = qcom_qmi_tlv(&m, 0x10, &n);
        r->reason = v && n == 2u ? le16(v) : MODEM_RADIO_NONE;
        v = qcom_qmi_tlv(&m, 0x11, &n);
        r->restricted = v && n == 1u ? v[0] : MODEM_RADIO_NONE;
        break;
    case CARD: v = qcom_qmi_tlv(&m, 0x10, &n); error = read_card(r, v, n); break;
    case NETWORK: error = read_network(r, &m); break;
    case SIGNAL: read_signal(r, &m); break;
    case IDENTITY: v = qcom_qmi_tlv(&m, 0x11, &n); r->imei = v ? n : 0; break;   /* its length only */
    default: break;
    }
    r->error[step] = error;
    if (step == SWITCH_ON && r->on_tries && r->on_tries <= TRIES) r->on_error[r->on_tries - 1u] = (int16_t)error;
    if (step == SWITCH_ON || step == SESSION) {r->step = 0; r->due = now + 500u;}   /* see what it did */
}

int modem_radio_row(const ModemRadio *r, unsigned index, char *out, size_t cap)
{
    if (!cap) return 0;
    int n;
    if (index == 0) {
        n = snprintf(out, cap, "[modem] radio mode %x (first %x) reason %x restricted %x, on: asked %u answer %d | asked %u answers %u silent %u errors %d %d %d %d %d %d %d "
                     "| imei digits %u", r->mode, r->first_mode, r->reason, r->restricted, r->on_tries, r->error[SWITCH_ON], r->asked, r->answers, r->silent, r->error[0],
                     r->error[1], r->error[2], r->error[3], r->error[4], r->error[5], r->error[6], r->imei == MODEM_RADIO_NONE ? 0 : r->imei);
        for (uint32_t i = 0; i < r->on_tries && i < TRIES && r->on_error[i] != -2 && n > 0 && (size_t)n < cap; ++i) n += snprintf(out + n, cap - (size_t)n, "%s%d", i ? " " : " | on answers ", r->on_error[i]);
    } else if (index == 1)
        n = snprintf(out, cap, "[modem] sim places %u (state/error/applications %u/%u/%u %u/%u/%u) in %x state %x error %x app %x state %x pin %x session %x (asked %u, answer %d)", r->cards, r->place[0][0], r->place[0][1], r->place[0][2], r->place[1][0],
                     r->place[1][1], r->place[1][2], r->card, r->card_state,
                     r->card_error, r->app_type, r->app_state, r->pin_state, r->provisioned, r->session_tries, r->error[SESSION]);
    else if (index == 2)
        n = snprintf(out, cap, "[modem] network registered %x cs %x ps %x radio %x roaming %x %03u-%02u '%s' gsm %d, lte rsrp %d rsrq %d snr %d, 5g rsrp %d snr %d", r->registration,
                     r->circuit, r->packet, r->radio, r->roaming, r->country, r->network, r->name, r->gsm, r->rsrp, r->rsrq, r->snr, r->rsrp5, r->snr5);
    else return 0;
    return n < 0 ? 0 : (size_t)n < cap ? n : (int)cap - 1;
}
