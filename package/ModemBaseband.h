/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* iOS's telephony on this modem: CommCenter speaks to Apple's PCIe basebands, and drivers/QcomSdx70Baseband (commcenter/) shows it one and
 * passes its messages on to a Qualcomm modem's services. This file is that component's owner here, in place of the one of the board it was
 * written for. Runs only with /chosen/coachz-baseband (board.toml's variant "cellular"). All calls on the modem's thread. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "ModemServices.h"

bool modem_baseband_wanted();
void modem_baseband_start(uint32_t local_node);
/* Every packet from the modem's router. */
void modem_baseband_packet(const uint8_t *packet, uint32_t length);
/* The bridge's work; node is the modem's. */
void modem_baseband_poll(const ModemServices *services, uint32_t node);
/* The next packet for the modem (null: none), and that it has gone. */
const uint8_t *modem_baseband_next(uint32_t *length);
void modem_baseband_sent();
/* How long the thread may sleep, ms. */
uint32_t modem_baseband_wait();
/* iOS has set the radio's mode itself. */
bool modem_baseband_mode_taken();
int modem_baseband_row(unsigned index, char *out, size_t cap);
