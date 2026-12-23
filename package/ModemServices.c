/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "ModemServices.h"
#include "QcomQrtr.h"
#ifdef KERNEL
#include <IOKit/IOLib.h>
#else
#include <stdio.h>
#endif
#include <string.h>

static uint32_t word(const uint8_t *p) {uint32_t v; memcpy(&v, p, 4); return v;}

void modem_services_packet(ModemServices *s, const uint8_t *packet, uint32_t length)
{
    if (length < QCOM_QRTR_HEADER + 20u || word(packet) != 1u) return;
    const uint32_t type = word(packet + 4), size = word(packet + 20);
    if (size < 20u || size > length - QCOM_QRTR_HEADER) return;
    const uint8_t *body = packet + QCOM_QRTR_HEADER;   /* command, service, instance, node, port */
    const uint32_t service = word(body + 4), instance = word(body + 8), port = word(body + 16);
    if (type == QCOM_QRTR_NEW_SERVER || type == QCOM_QRTR_DEL_SERVER) {
        uint32_t i = 0;
        while (i < s->count && (s->service[i].service != service || s->service[i].instance != instance || s->service[i].port != port)) ++i;
        if (type == QCOM_QRTR_DEL_SERVER) {
            if (i == s->count) return;
            s->service[i] = s->service[s->count - 1u];
            s->count--;
            s->removed++;
        } else if (i == s->count) {
            if (s->count == MODEM_SERVICES_MAX) {s->dropped++; return;}
            s->service[i].service = service; s->service[i].instance = instance; s->service[i].port = port;
            s->count++;
        }
    } else if (type == QCOM_QRTR_NEW_LOOKUP) {
        uint32_t i = 0;
        while (i < s->lookups && (s->lookup[i].service != service || s->lookup[i].instance != instance)) ++i;
        if (i < s->lookups) return;
        if (s->lookups == MODEM_LOOKUPS_MAX) {s->dropped++; return;}
        s->lookup[i].service = service; s->lookup[i].instance = instance;
        s->lookups++;
    }
}

int modem_services_row(const ModemServices *s, unsigned index, char *out, size_t cap)
{
    const uint32_t count = s->count, lookups = s->lookups, rows = (count + MODEM_SERVICES_PER_ROW - 1u) / MODEM_SERVICES_PER_ROW;
    if (!cap || index > rows) return 0;
    int n;
    if (index == rows) {
        n = snprintf(out, cap, "[modem] looks for (removed %u, dropped %u):", s->removed, s->dropped);
        for (uint32_t i = 0; i < lookups && n > 0 && (size_t)n < cap; ++i)
            n += snprintf(out + n, cap - (size_t)n, " %x:%x", s->lookup[i].service, s->lookup[i].instance);
    } else {
        n = snprintf(out, cap, "[modem] svc");
        for (uint32_t i = index * MODEM_SERVICES_PER_ROW; i < count && i < (index + 1u) * MODEM_SERVICES_PER_ROW && n > 0 && (size_t)n < cap; ++i)
            n += snprintf(out + n, cap - (size_t)n, " %x:%x@%x", s->service[i].service, s->service[i].instance, s->service[i].port);
    }
    return n < 0 ? 0 : (size_t)n < cap ? n : (int)cap - 1;
}
