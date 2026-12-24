/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What iOS may not ask of the real modem, unless its owner (allow, sends) says so. CommCenter's messages (QMI) pass here on their way out of the bridge (ModemBaseband.cpp): the ones
 * that would send a text, place a call, change the network's or the SIM's own settings, or stop the modem are answered here instead. */
#ifndef MODEM_GUARD_H
#define MODEM_GUARD_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_GUARD_ANSWER 14u
/* What the owner allows; nothing without it. */
#define MODEM_GUARD_SESSIONS 1u   /* start a network session */
#define MODEM_GUARD_ATTACH 2u     /* the carrier's settings for the attach */
#define MODEM_GUARD_TEXTS 4u      /* the text service: receive, and send as many as sends says */
typedef struct {
    uint32_t allow, sends;                               /* sends: texts that may still go out */
    uint32_t passed, texts, calls, sim, network, mode;   /* what was held back, by kind */
    uint32_t last_text;                                  /* the text service's message refused last */
    int32_t asked_mode;                                  /* the radio mode iOS asked for last and got; -1: none yet */
    uint32_t sessions, started, start_error, start_reason;   /* sessions held back, started, and why the last one did not (kind << 16 | reason) */
    uint32_t attach_error, sent;                         /* what the modem said about the attach settings; texts let out */
} ModemGuard;
/* 0: the message may go to the modem. Otherwise the length of the answer to give in the modem's place (out: MODEM_GUARD_ANSWER bytes). */
uint32_t modem_guard(ModemGuard *g, uint32_t service, const uint8_t *message, uint32_t length, uint8_t *out);
/* The same for the modem's messages to iOS. */
uint32_t modem_guard_reply(ModemGuard *g, uint32_t service, const uint8_t *message, uint32_t length, uint8_t *out);
#ifdef __cplusplus
}
#endif
#endif
