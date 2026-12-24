/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* This side as a client of the modem's own services (QMI over the IPC router), one question at a time: the radio's mode (DMS, 2), the SIM
 * (UIM, 11), the network and its signal (NAS, 3). With online set it also switches the radio on, and gives the SIM's application to the
 * modem when it has none (a change the modem forgets at its restart). It never sends a PIN, changes no network choice, and keeps no
 * subscriber data: of the IMEI only its length, of the SIM only its states. */
#ifndef MODEM_RADIO_H
#define MODEM_RADIO_H
#include <stddef.h>
#include <stdint.h>
#include "ModemServices.h"
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_RADIO_REQUEST 64u
#define MODEM_RADIO_NONE 0xffffu
#define MODEM_RADIO_QUESTIONS 7u
typedef struct {
    uint8_t online;                 /* set by the owner: switch the radio on */
    uint8_t by_place;               /* set by the owner: the SIM in the second place gets the second subscription (iOS), not the first */
    uint8_t step, waiting;          /* the question next or asked (MODEM_RADIO_NONE: none) */
    uint16_t transaction;
    uint32_t sent, due;             /* ms */
    uint32_t asked, answers, silent;
    int32_t error[MODEM_RADIO_QUESTIONS];   /* the last answer to each: 0, a QMI error, -1 malformed, -2 none yet */
    uint32_t mode, first_mode, reason, restricted, on_tries, on_at, imei;
    uint32_t cards, card, card_state, card_error, app_type, app_state, pin_state, provisioned, session_tries;   /* card: the first one that is in (from 0) */
    uint8_t aid[32], aid_length;
    uint8_t place[2][3];            /* the two card places: state, error, applications */
    int16_t on_error[12];           /* the answer to each try to switch on (-2: none) */
    uint32_t registration, circuit, packet, radio, roaming, country, network;
    char name[32];
    int32_t gsm, rsrp, rsrq, snr, rsrp5, snr5;
} ModemRadio;
void modem_radio_start(ModemRadio *r, int online);
/* The request to send now, into out (MODEM_RADIO_REQUEST bytes): its length and the modem's port for it; 0 when there is none. */
uint32_t modem_radio_next(ModemRadio *r, const ModemServices *s, uint32_t now, uint8_t *out, uint32_t *port);
/* Another client decides about the radio's mode from here on. */
void modem_radio_leave_mode(ModemRadio *r);
void modem_radio_answer(ModemRadio *r, uint32_t now, const uint8_t *data, uint32_t length);
int modem_radio_row(const ModemRadio *r, unsigned index, char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
