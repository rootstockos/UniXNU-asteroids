/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What the modem says on the IPC router, kept for the log: the services it announces and the ones it looks for (service, instance, port), each
 * once. Reads router packets (QRTR version 1) and never answers. */
#ifndef MODEM_SERVICES_H
#define MODEM_SERVICES_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_SERVICES_MAX 128u
#define MODEM_LOOKUPS_MAX 24u
#define MODEM_SERVICES_PER_ROW 12u
typedef struct {
    struct {uint32_t service, instance, port;} service[MODEM_SERVICES_MAX];
    struct {uint32_t service, instance;} lookup[MODEM_LOOKUPS_MAX];
    uint32_t count, lookups, removed, dropped;
} ModemServices;
void modem_services_packet(ModemServices *s, const uint8_t *packet, uint32_t length);
/* Row index of the list as text into out: its length, 0 past the last row. */
int modem_services_row(const ModemServices *s, unsigned index, char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
