/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The remote storage service the modem looks for on this side of the IPC router (RMTFS, QMI service 14), as a plain message handler (no
 * allocation, no waiting, no disk): the modem's EFS partitions, here copies in memory. What the modem writes changes the copy only. Data
 * moves through a buffer both sides may access; the messages carry physical addresses in it. */
#ifndef MODEM_STORAGE_H
#define MODEM_STORAGE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_RMTFS_SERVICE 14u
#define MODEM_STORAGE_FILES 4u
#define MODEM_STORAGE_SECTOR 512u
#define MODEM_STORAGE_ANSWER 32u   /* the longest RMTFS answer */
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
#ifdef __cplusplus
}
#endif
#endif
