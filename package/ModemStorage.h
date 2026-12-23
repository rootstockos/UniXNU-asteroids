/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The services the modem looks for on this side of the IPC router, as plain message handlers (no allocation, no waiting, no disk):
 * - remote storage (RMTFS, QMI service 14): the modem's EFS partitions, here copies in memory. What the modem writes changes the copy only.
 *   Data moves through a buffer both sides may access; the messages carry physical addresses in it.
 * - files (TFTP over the router, service 4096): there are none; every request is refused, its name kept for the log.
 * - this side as a client of the modem's device management service (DMS, 2): asks the radio's mode and sets it to low power. */
#ifndef MODEM_STORAGE_H
#define MODEM_STORAGE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_RMTFS_SERVICE 14u
#define MODEM_TFTP_SERVICE 4096u
#define MODEM_DMS_SERVICE 2u
#define MODEM_STORAGE_FILES 4u
#define MODEM_STORAGE_SECTOR 512u
#define MODEM_STORAGE_ANSWER 32u   /* the longest RMTFS answer */
#define MODEM_TFTP_NAMES 6u
typedef struct {
    struct {uint8_t *data; uint32_t bytes, opened, read, written;} file[MODEM_STORAGE_FILES];   /* sectors read and written */
    uint8_t *shared;
    uint64_t shared_pa;
    uint32_t shared_bytes;
    uint32_t requests, refused, past_end, last_message;
    char unknown[40];   /* the last path asked for that is not one of the files */
} ModemStorage;
/* The partition of file index, and the path the modem opens it by. */
extern const char *const modem_storage_partition[MODEM_STORAGE_FILES];
extern const char *const modem_storage_path[MODEM_STORAGE_FILES];
/* Answers one request (a whole QMI message) into out (MODEM_STORAGE_ANSWER bytes); returns the answer's length, 0 for none. */
uint32_t modem_storage_answer(ModemStorage *s, const uint8_t *request, uint32_t length, uint8_t *out);

typedef struct {
    uint32_t reads, writes;
    char name[MODEM_TFTP_NAMES][64];   /* the first few different ones; a write's starts with '>' */
} ModemFiles;
/* Refuses one TFTP request; returns the answer's length (at most 32), 0 for none. */
uint32_t modem_files_answer(ModemFiles *f, const uint8_t *request, uint32_t length, uint8_t *out);

/* A DMS request: the mode asked (set 0) or low power set (set 1); returns its length (at most 11). */
uint32_t modem_radio_request(int set, uint16_t transaction, uint8_t *out);
/* The answer to either: 0 and, for the first, *mode; else the QMI error, or -1 when it is no such answer. */
int modem_radio_answer(const uint8_t *data, uint32_t length, uint16_t *transaction, uint32_t *mode);
#ifdef __cplusplus
}
#endif
#endif
