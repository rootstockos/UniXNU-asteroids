/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What iOS may not ask of the real modem yet. CommCenter's messages (QMI) pass here on their way out of the bridge (ModemBaseband.cpp): the ones
 * that would send a text, place a call, change the network's or the SIM's own settings, or stop the modem are answered here instead. */
#ifndef MODEM_GUARD_H
#define MODEM_GUARD_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_GUARD_ANSWER 14u
typedef struct {
    uint32_t passed, texts, calls, sim, network, mode;   /* what was held back, by kind */
    uint32_t last_text;                                  /* the text service's message refused last */
    int32_t asked_mode;                                  /* the radio mode iOS asked for last and got; -1: none yet */
} ModemGuard;
/* 0: the message may go to the modem. Otherwise the length of the answer to give in the modem's place (out: MODEM_GUARD_ANSWER bytes). */
uint32_t modem_guard(ModemGuard *g, uint32_t service, const uint8_t *message, uint32_t length, uint8_t *out);
#ifdef __cplusplus
}
#endif
#endif
