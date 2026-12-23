/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Message layouts: linux-msm/rmtfs qmi_rmtfs.qmi and rmtfs.c, tqftpserv.c (both BSD-3-Clause, used as documentation), QMI DMS. */
#include "ModemStorage.h"
#include "QcomQrtr.h"
#include <string.h>

const char *const modem_storage_partition[MODEM_STORAGE_FILES] = {"modemst1", "modemst2", "fsg", "fsc"};
const char *const modem_storage_path[MODEM_STORAGE_FILES] = {"/boot/modem_fs1", "/boot/modem_fs2", "/boot/modem_fsg", "/boot/modem_fsc"};

enum {OPEN = 1, CLOSE = 2, TRANSFER = 3, ALLOCATE = 4, DEVICE_ERROR = 5};
enum {MALFORMED = 1, INTERNAL = 3, NOT_SUPPORTED = 94};   /* QMI errors */

static uint32_t le32(const uint8_t *p) {return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static uint8_t *put(uint8_t *p, uint64_t v, unsigned n) {while (n--) {*p++ = (uint8_t)v; v >>= 8;} return p;}
static uint8_t *tlv(uint8_t *p, uint8_t type, uint64_t v, unsigned n) {*p++ = type; return put(put(p, n, 2), v, n);}

static int file_of(const QcomQmiMessage *m)   /* ids are the index plus one */
{
    uint32_t n = 0;
    const uint8_t *v = qcom_qmi_tlv(m, 1, &n);
    const uint32_t id = v && n == 4u ? le32(v) : 0u;
    return id && id <= MODEM_STORAGE_FILES ? (int)id - 1 : -1;
}

static int transfer(ModemStorage *s, const QcomQmiMessage *m)
{
    uint32_t dn = 0, vn = 0;
    const uint8_t *direction = qcom_qmi_tlv(m, 2, &dn), *v = qcom_qmi_tlv(m, 3, &vn);
    const int f = file_of(m);
    if (f < 0 || !direction || dn != 1u || direction[0] > 1u || !v || vn < 1u || vn != 1u + 12u * v[0]) return MALFORMED;
    if (!s->file[f].data || !s->shared) return INTERNAL;
    /* All or nothing: every piece is checked before the first is moved. */
    for (int move = 0; move < 2; ++move) {
        for (uint32_t i = 0; i < v[0]; ++i) {
            const uint8_t *e = v + 1 + 12u * i;
            const uint64_t at = (uint64_t)le32(e) * MODEM_STORAGE_SECTOR, bytes = (uint64_t)le32(e + 8) * MODEM_STORAGE_SECTOR;
            const uint64_t pa = le32(e + 4), size = s->file[f].bytes;
            if (!move) {
                if (pa < s->shared_pa || pa - s->shared_pa > s->shared_bytes || bytes > s->shared_bytes - (pa - s->shared_pa)) return MALFORMED;
                if (direction[0] && (at > size || bytes > size - at)) {s->past_end++; return INTERNAL;}
                continue;
            }
            uint8_t *window = s->shared + (pa - s->shared_pa);
            if (direction[0]) {
                memcpy(s->file[f].data + at, window, (size_t)bytes);
                s->file[f].written += (uint32_t)(bytes / MODEM_STORAGE_SECTOR);
            } else {   /* zeros past the end */
                const uint64_t there = at >= size ? 0 : bytes < size - at ? bytes : size - at;
                if (there) memcpy(window, s->file[f].data + at, (size_t)there);
                if (there < bytes) {memset(window + there, 0, (size_t)(bytes - there)); s->past_end++;}
                s->file[f].read += (uint32_t)(bytes / MODEM_STORAGE_SECTOR);
            }
        }
    }
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");   /* before the answer tells the modem */
#endif
    return 0;
}

static int open_file(ModemStorage *s, const QcomQmiMessage *m, uint32_t *id)
{
    uint32_t n = 0;
    const uint8_t *path = qcom_qmi_tlv(m, 1, &n);
    if (!path || !n) return MALFORMED;
    while (n && !path[n - 1]) --n;   /* a sender may count the terminating zero */
    for (uint32_t i = 0; i < MODEM_STORAGE_FILES; ++i) {
        if (n != strlen(modem_storage_path[i]) || memcmp(path, modem_storage_path[i], n) || !s->file[i].data) continue;
        s->file[i].opened++;
        *id = i + 1u;
        return 0;
    }
    uint32_t k = 0;
    for (; k < n && k < sizeof s->unknown - 1; ++k) s->unknown[k] = path[k] >= 32 && path[k] < 127 ? (char)path[k] : '.';
    s->unknown[k] = 0;
    return INTERNAL;
}

uint32_t modem_storage_answer(ModemStorage *s, const uint8_t *request, uint32_t length, uint8_t *out)
{
    QcomQmiMessage m;
    if (qcom_qmi_parse(request, length, &m) || m.type != QCOM_QMI_REQUEST) return 0;
    s->requests++;
    s->last_message = m.message;
    uint32_t id = 0, n = 0;
    int error = 0;
    switch (m.message) {
    case OPEN: error = open_file(s, &m, &id); break;
    case CLOSE: error = file_of(&m) < 0 ? MALFORMED : 0; break;
    case TRANSFER: error = transfer(s, &m); break;
    case ALLOCATE: {
        const uint8_t *size = qcom_qmi_tlv(&m, 2, &n);
        error = file_of(&m) < 0 || !size || n != 4u ? MALFORMED : le32(size) > s->shared_bytes ? INTERNAL : 0;
        break;
    }
    case DEVICE_ERROR: error = file_of(&m) < 0 ? MALFORMED : 0; break;
    default: error = NOT_SUPPORTED; break;
    }
    if (error) s->refused++;
    uint8_t *p = tlv(out + QCOM_QMI_HEADER, 2, error ? 1u | (uint32_t)error << 16 : 0u, 4);
    if (!error && m.message == OPEN) p = tlv(p, 0x10, id, 4);
    if (!error && m.message == ALLOCATE) p = tlv(p, 0x10, s->shared_pa, 8);
    if (!error && m.message == DEVICE_ERROR) p = tlv(p, 0x10, 0, 1);
    out[0] = QCOM_QMI_RESPONSE;
    put(out + 1, m.transaction, 2);
    put(out + 3, m.message, 2);
    put(out + 5, (uint64_t)(p - out - QCOM_QMI_HEADER), 2);
    return (uint32_t)(p - out);
}

uint32_t modem_files_answer(ModemFiles *f, const uint8_t *request, uint32_t length, uint8_t *out)
{
    if (length < 4u || request[0] || (request[1] != 1u && request[1] != 2u)) return 0;   /* a read or a write request */
    const int write = request[1] == 2u;
    if (write) f->writes++; else f->reads++;
    char name[sizeof f->name[0]];
    uint32_t k = 0;
    if (write) name[k++] = '>';
    for (uint32_t i = 2; i < length && request[i] && k < sizeof name - 1; ++i)
        name[k++] = request[i] > 32 && request[i] < 127 ? (char)request[i] : '.';
    name[k] = 0;
    for (uint32_t i = 0; i < MODEM_TFTP_NAMES; ++i) {
        if (!f->name[i][0]) memcpy(f->name[i], name, k + 1u);
        if (!strcmp(f->name[i], name)) break;
    }
    static const uint8_t none[] = "\0\5\0\1file not found";   /* an error: code 1, its text ends in a zero */
    memcpy(out, none, sizeof none);
    return sizeof none;
}

uint32_t modem_radio_request(int set, uint16_t transaction, uint8_t *out)
{
    out[0] = QCOM_QMI_REQUEST;
    put(out + 1, transaction, 2);
    put(out + 3, set ? 0x2e : 0x2d, 2);
    put(out + 5, set ? 4 : 0, 2);
    if (!set) return QCOM_QMI_HEADER;
    return (uint32_t)(tlv(out + QCOM_QMI_HEADER, 1, 1, 1) - out);   /* mode 1: low power */
}

int modem_radio_answer(const uint8_t *data, uint32_t length, uint16_t *transaction, uint32_t *mode)
{
    QcomQmiMessage m;
    uint32_t n = 0;
    if (qcom_qmi_parse(data, length, &m) || m.type != QCOM_QMI_RESPONSE || (m.message != 0x2d && m.message != 0x2e)) return -1;
    const uint8_t *result = qcom_qmi_tlv(&m, 2, &n);
    if (!result || n != 4u) return -1;
    *transaction = m.transaction;
    if (result[0] | result[1]) {const int error = result[2] | result[3] << 8; return error ? error : -1;}
    const uint8_t *value = qcom_qmi_tlv(&m, 1, &n);
    if (m.message == 0x2d && value && n == 1u) *mode = value[0];
    return 0;
}
