/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Message numbers: libqmi's data/qmi-service-{dms,nas,wms,voice,uim}.json (used as documentation). */
#include "ModemGuard.h"

enum {WDS = 1, DMS = 2, NAS = 3, WMS = 5, VOICE = 9, UIM = 11};
enum {OK = 0, CALL_FAILED = 14, NOT_SUPPORTED = 94};

static uint32_t le16(const uint8_t *p) {return p[0] | (uint32_t)p[1] << 8;}
static uint32_t answer(const uint8_t *m, uint32_t error, uint8_t *out)
{
    const uint8_t a[MODEM_GUARD_ANSWER] = {2, m[1], m[2], m[3], m[4], 7, 0, 2, 4, 0, error != OK, 0, (uint8_t)error, 0};
    for (uint32_t i = 0; i < sizeof a; ++i) out[i] = a[i];
    return sizeof a;
}
/* The field id when it has this size, else null. */
static const uint8_t *field(const uint8_t *m, uint32_t length, uint8_t id, uint32_t bytes)
{
    for (uint32_t at = 7; length - at >= 3;) {
        const uint32_t size = le16(m + at + 1);
        if (size > length - at - 3) return 0;
        if (m[at] == id) return size == bytes ? m + at + 3 : 0;
        at += 3 + size;
    }
    return 0;
}

uint32_t modem_guard(ModemGuard *g, uint32_t service, const uint8_t *m, uint32_t length, uint8_t *out)
{
    if (length < 7 || m[0] != 0) return 0;   /* not a request */
    const uint32_t message = le16(m + 3);
    switch (service) {
    case WDS:
        if (message == 0x20) {   /* start a network session: what costs money */
            if (!(g->allow & MODEM_GUARD_SESSIONS)) {
                g->sessions++;
                return answer(m, CALL_FAILED, out);
            }
            g->started++;
        }
        /* The carrier's settings for the attach (Set Attach Profile Info 3GPP). Without network sessions the modem keeps its own and is
         * attached; a refusal makes CommCenter reset the baseband, so it is told yes. */
        if (message == 0xc8 && !(g->allow & MODEM_GUARD_ATTACH)) {
            g->network++;
            return answer(m, OK, out);
        }
        break;
    case WMS:
        if (g->allow & MODEM_GUARD_TEXTS) {
            /* Is the service ready: refused, iOS neither sends nor receives. And the newer way to acknowledge a text (the older is 0x37):
             * refused, the network would send the text again and again. */
            if (message == 0x5c || message == 0x5a) break;
            if ((message == 0x20 || message == 0x59) && g->sends) {   /* iOS also sends some by itself, to register the number */
                g->sends--;
                g->sent++;
                break;
            }
        }
        /* Only what is known to send nothing and change nothing on the card: there are several ways to send (0x20, 0x42 and newer ones). */
        if (!(message <= 0x1e || message == 0x22 || (message >= 0x30 && message <= 0x41 && message != 0x35) || (message >= 0x43 && message <= 0x4e))) {
            g->texts++;
            g->last_text = message;
            return answer(m, NOT_SUPPORTED, out);
        }
        break;
    case VOICE:
        /* dial, change a supplementary service or its password, USSD (both ways to start one) */
        if (message == 0x20 || message == 0x33 || message == 0x39 || message == 0x3a || message == 0x43) {
            g->calls++;
            return answer(m, NOT_SUPPORTED, out);
        }
        break;
    case UIM:
        /* write a file or a record, PIN protection, verify, unblock and change, remove a lock */
        if (message == 0x22 || message == 0x23 || (message >= 0x25 && message <= 0x29)) {
            g->sim++;
            return answer(m, NOT_SUPPORTED, out);
        }
        break;
    case NAS:
        if (message == 0x33) {   /* the choice of networks stays as the phone has it */
            g->network++;
            return answer(m, OK, out);
        }
        break;
    case DMS:
        if (message == 0x2e) {   /* the radio on (0) or in low power (1); never offline, reset or off */
            const uint8_t *asked = field(m, length, 1, 1);
            const int32_t mode = asked ? *asked : -1;
            if (mode != 0 && mode != 1) {
                g->mode++;
                return answer(m, OK, out);
            }
            g->asked_mode = mode;
        } else if (message == 0x3a) {   /* factory defaults */
            g->mode++;
            return answer(m, NOT_SUPPORTED, out);
        }
        break;
    default:
        break;
    }
    g->passed++;
    return 0;
}

uint32_t modem_guard_reply(ModemGuard *g, uint32_t service, const uint8_t *m, uint32_t length, uint8_t *out)
{
    if (service != WDS || length < 7 || m[0] != 2) return 0;
    const uint32_t message = le16(m + 3);
    const uint8_t *result = field(m, length, 2, 4);
    const uint32_t error = !result ? 0xffff : le16(result) ? le16(result + 2) : OK;
    if (message == 0x20) {
        const uint8_t *why = field(m, length, 0x11, 4);   /* the kind and the reason; 0x10 has only an older number */
        g->start_error = error;
        g->start_reason = error && why ? le16(why) << 16 | le16(why + 2) : 0;
    } else if (message == 0xc8) {
        g->attach_error = error;
        if (error) return answer(m, OK, out);   /* the modem stays with its own: see above. The log has the error */
    }
    return 0;
}
