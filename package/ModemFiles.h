/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The file service the modem looks for on the IPC router (service 4096: TFTP with Qualcomm's options). It reads the phone's own files (the
 * carrier settings in its firmware partition) and has a place of its own for what it writes: that lives in memory only and is gone at the
 * restart. Each transfer has its own port, as the protocol asks. No waiting: small answers go out through send, the blocks of a file are
 * made one at a time by modem_files_block when there is room for them. */
#ifndef MODEM_FILES_H
#define MODEM_FILES_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define MODEM_TFTP_SERVICE 4096u
#define MODEM_FILES_TRANSFERS 4u
#define MODEM_FILES_KEPT 12u              /* files the modem wrote */
#define MODEM_FILES_WRITE_MOST (1u << 20) /* the largest of them */
#define MODEM_FILES_BLOCK 7680u           /* the largest block; a larger one asked for is answered with this */
#define MODEM_FILES_NAME 160u
#define MODEM_FILES_NAMES 6u
#define MODEM_FILES_PORT 0x4600u          /* the transfers' ports: this and the 255 after it, in turn; 0x4100 and on are the CommCenter bridge's */
#define MODEM_FILES_ANSWER 160u

typedef struct {
    uint8_t *data;
    uint32_t bytes;
} ModemBytes;
typedef struct {
    uint8_t used, writing, last_sent;
    uint32_t port, node, peer;
    uint32_t block, window, seek, end;   /* block: bytes in one; end: where a read stops */
    uint32_t next, stop;                 /* reads: blocks sent, and the block the window ends at; writes: blocks received */
    uint32_t touched;                    /* for choosing one to give up */
    ModemBytes file;                     /* reads: the whole file; writes: the buffer */
    uint32_t written;
    char name[MODEM_FILES_NAME];
} ModemTransfer;
typedef struct {
    void *context;
    /* A whole file of the firmware partition into memory made with modem_files_memory; 0 when there. */
    int (*load)(void *context, const char *path, ModemBytes *file);
    void (*send)(void *context, uint32_t port, uint32_t node, uint32_t peer, const uint8_t *data, uint32_t length);
    ModemTransfer transfer[MODEM_FILES_TRANSFERS];
    struct {char name[MODEM_FILES_NAME]; ModemBytes file;} kept[MODEM_FILES_KEPT];
    struct {char name[MODEM_FILES_NAME]; ModemBytes file;} last;   /* the last file read, for the next request */
    uint32_t ports, clock;
    uint32_t reads, writes, absent, done, broken, blocks, kib;     /* for the log */
    char missing[MODEM_FILES_NAMES][MODEM_FILES_NAME];             /* the first few different names that were not there */
} ModemFiles;

uint8_t *modem_files_memory(uint32_t bytes);
void modem_files_free(ModemBytes *file);
/* A packet to the service's port. */
void modem_files_request(ModemFiles *f, uint32_t node, uint32_t peer, const uint8_t *data, uint32_t length);
/* A packet to one of the transfers' ports; 0 when it is none of them. */
int modem_files_packet(ModemFiles *f, uint32_t port, uint32_t node, uint32_t peer, const uint8_t *data, uint32_t length);
/* The next block due into out (MODEM_FILES_BLOCK + 4 bytes): its length and where it goes, 0 when none is due. */
uint32_t modem_files_block(ModemFiles *f, uint8_t *out, uint32_t *port, uint32_t *node, uint32_t *peer);
/* The log's rows: row index into out, 0 past the last. */
int modem_files_row(const ModemFiles *f, unsigned index, char *out, size_t cap);
#ifdef __cplusplus
}
#endif
#endif
