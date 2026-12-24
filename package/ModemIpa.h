/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Mobile data: the IPA, the block that moves packets between the modem and memory (Qualcomm IP Accelerator, version 5.2 with its transfer
 * engine GSI on SM7635), and the talk with the modem about it. Off without the boot argument modem-data=N:
 *   1  the hardware, the handshake and the packet channels, but iOS cannot start a network session: nothing goes over the SIM;
 *   2  iOS starts and stops the sessions itself, by its own switches (Cellular Data, Data Roaming).
 * modem-data-mb=N: no more than N megabytes for each start of the phone, both ways together (20 without it, 0: no limit). Then nothing is
 * sent, passed on or started any more. The network's count can be a little higher: what it had sent already, and its own headers.
 * All calls on the modem's thread (ModemProbe.cpp). */
#pragma once
#include <stddef.h>
#include <stdint.h>
extern "C" {
#include "QcomSmem.h"
}
#include "ModemServices.h"

/* The ports of this side's IPA service and of its questions to the modem's. */
constexpr uint32_t kModemIpaHost = 0x4006, kModemIpaClient = 0x4007;
constexpr uint32_t kModemIpaService = 0x31, kModemIpaHostInstance = 0x101;
/* A message from one of the two ports. */
using ModemIpaSend = void (*)(uint32_t from, uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);

/* Before the modem starts: the firmware, the rings and the tables. */
void modem_ipa_start(const QcomSmemPartition &part, ModemIpaSend send);
/* The value of modem-data once the hardware is up, 0 otherwise. */
unsigned modem_ipa_level();
/* Messages to kModemIpaHost and kModemIpaClient. */
void modem_ipa_host(uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);
void modem_ipa_client(uint32_t node, uint32_t port, const uint8_t *data, uint32_t length);
void modem_ipa_poll(const ModemServices *services, uint32_t node);
/* Whether iOS may start a network session now: modem-data=2, the way is open, and the limit is not reached. */
bool modem_ipa_sessions();
/* Packets moved a moment ago: look again soon. */
bool modem_ipa_busy();
int modem_ipa_row(unsigned index, char *out, size_t cap);
