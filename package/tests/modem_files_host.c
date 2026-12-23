// SPDX-License-Identifier: MIT
// ModemFiles.c against a client that asks as the modem does: options, windows, lost answers, damaged requests.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ModemFiles.h"
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; printf("modem files: FAILED line %d: %s\n", __LINE__, #x);}} while (0)
static ModemFiles f;
static uint8_t file[20000], answer[MODEM_FILES_ANSWER + 1];
static uint32_t answered, from, loads;
static char loaded[MODEM_FILES_NAME];
static int load(void *c, const char *path, ModemBytes *b) {
    (void)c; ++loads; strcpy(loaded, path);
    if (strcmp(path, "image/modem_pr/a.mbn")) return 2;
    b->data = modem_files_memory(sizeof file); b->bytes = sizeof file; memcpy(b->data, file, sizeof file);
    return 0;
}
static void reply(void *c, uint32_t port, uint32_t node, uint32_t peer, const uint8_t *d, uint32_t n) {
    (void)c; CHECK(node == 0 && peer == 7 && n <= MODEM_FILES_ANSWER); from = port; answered = n; memcpy(answer, d, n); answer[n] = 0;
}
static void ask(const char *bytes, uint32_t n) {   // from an exact copy, so that a read past the end shows
    uint8_t *exact = malloc(n); memcpy(exact, bytes, n); answered = 0; modem_files_request(&f, 0, 7, exact, n); free(exact);
}
#define ASK(s) ask(s, sizeof s)
static int packet(const uint8_t *d, uint32_t n) {
    uint8_t *exact = malloc(n ? n : 1); memcpy(exact, d, n); answered = 0; const int r = modem_files_packet(&f, from, 0, 7, exact, n); free(exact); return r;
}
static void ack(uint32_t b) {const uint8_t p[4] = {0, 4, (uint8_t)(b >> 8), (uint8_t)b}; packet(p, 4);}
static uint8_t block[MODEM_FILES_BLOCK + 4];
static uint32_t next(void) {uint32_t a = 0, b = 9, c = 0, n = modem_files_block(&f, block, &a, &b, &c); if (n) CHECK(a == from && b == 0 && c == 7 && block[1] == 3); return n;}
static int options(const char *want, uint32_t n) {return answered == n && !memcmp(answer, want, n);}
#define OPTIONS(s) options("\0\6" s, sizeof("\0\6" s))
static uint8_t got[20001]; static uint32_t total;
static int whole(uint32_t size, uint32_t window) {   // reads to the end; the count of blocks
    int blocks = 0; total = 0; ack(0);
    for (;;) {
        uint32_t n, inside = 0, last = 0;
        while ((n = next())) {
            CHECK(((uint32_t)block[2] << 8 | block[3]) == (uint32_t)++blocks && n - 4 <= size && total + n - 4 <= sizeof got);
            memcpy(got + total, block + 4, n - 4); total += n - 4; ++inside; last = n - 4 < size;
        }
        CHECK(inside && inside <= window && (last || inside == window));
        ack((uint32_t)blocks);
        if (last) return blocks;
        if (blocks > 30000) return -1;
    }
}
static int data(uint32_t b, const char *d, uint32_t n) {uint8_t p[600] = {0, 3, (uint8_t)(b >> 8), (uint8_t)b}; memcpy(p + 4, d, n); return packet(p, n + 4);}
int main(void) {
    for (unsigned i = 0; i < sizeof file; ++i) file[i] = (uint8_t)(i * 7 + i / 256);
    f.load = load; f.send = reply;
    // a whole file with the modem's options
    ASK("\0\1/readonly/firmware/image/modem_pr/a.mbn\0octet\0blksize\0" "7680\0timeoutms\0" "1000\0tsize\0" "0\0wsize\0" "10");
    CHECK(OPTIONS("blksize\0" "7680\0timeoutms\0" "1000\0tsize\0" "20000\0wsize\0" "10") && from == MODEM_FILES_PORT && !strcmp(loaded, "image/modem_pr/a.mbn"));
    CHECK(!next() && whole(7680, 10) == 3 && total == 20000 && !memcmp(got, file, total) && f.done == 1 && !f.transfer[0].used);
    // again: from memory; small blocks, a window of 3; a block larger than ours is made smaller
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0OCTET\0blksize\0" "8"); CHECK(loads == 2 && answered && from == MODEM_FILES_PORT + 1);
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0wsize\0" "3\0blksize\0" "100"); CHECK(loads == 2 && f.broken == 1);
    CHECK(whole(100, 3) == 201 && total == 20000 && !memcmp(got, file, total));   // 200 full ones and an empty one
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0blksize\0" "60000"); CHECK(OPTIONS("blksize\0" "7680\0timeoutms\0" "1000\0wsize\0" "1"));
    // part of it
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0blksize\0" "512\0rsize\0" "1024\0seek\0" "300\0wsize\0" "4");
    CHECK(OPTIONS("blksize\0" "512\0timeoutms\0" "1000\0wsize\0" "4\0rsize\0" "1024\0seek\0" "300") && whole(512, 4) == 3 && total == 1024 && !memcmp(got, file + 300, 1024));
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0rsize\0" "2000000000\0seek\0" "19990"); CHECK(whole(512, 1) == 1 && total == 10);
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0seek\0" "2000000000"); CHECK(whole(512, 1) == 1 && total == 0);
    // a lost block: sent again from there; an old acknowledgement and one from the future are ignored
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0wsize\0" "4\0blksize\0" "1000"); ack(0);
    for (int i = 0; i < 4; ++i) CHECK(next() == 1004);
    CHECK(!next()); ack(2); CHECK(next() == 1004 && block[3] == 3 && !memcmp(block + 4, file + 2000, 1000)); ack(40); ack(9);
    CHECK(next() && block[3] == 4 && next() && next() && block[3] == 6 && !next());
    // it has enough
    const uint8_t enough[] = {0, 5, 0, 9, 0}; const uint32_t done = f.done; CHECK(packet(enough, 5) && f.done == done + 1 && !next() && !packet(enough, 5));
    // without options the first block comes at once
    ASK("\0\1/readonly/firmware/modem_pr/a.mbn\0octet"); CHECK(!answered); from = MODEM_FILES_PORT + ((f.ports - 1) & 255); CHECK(next() == 516 && block[3] == 1);
    ack(1); CHECK(next() == 516 && block[3] == 2);
    // not there
    ASK("\0\1/readonly/vendor/mbn/x\0octet"); CHECK(answer[1] == 5 && answer[3] == 1 && f.absent == 1 && !strcmp(f.missing[0], "/readonly/vendor/mbn/x"));
    ASK("\0\1/readwrite/server_check.txt\0octet"); CHECK(answer[1] == 5 && answer[3] == 1 && f.absent == 2);
    ASK("\0\1/readonly/firmware/image/../x\0octet"); CHECK(answer[1] == 5 && answer[3] == 2);
    // writes: kept in memory and read back; only below /readwrite/
    ASK("\0\2/readwrite/server_check.txt\0octet\0blksize\0" "512\0wsize\0" "2\0tsize\0" "5"); CHECK(OPTIONS("blksize\0" "512\0timeoutms\0" "1000\0tsize\0" "5\0wsize\0" "2"));
    CHECK(data(1, "hello", 5) && answered == 4 && answer[1] == 4 && answer[3] == 1);
    ASK("\0\1/readwrite/server_check.txt\0octet\0tsize\0" "0"); CHECK(OPTIONS("blksize\0" "512\0timeoutms\0" "1000\0tsize\0" "5\0wsize\0" "1") && whole(512, 1) == 1 && total == 5 && !memcmp(got, "hello", 5));
    ASK("\0\2/readwrite/server_check.txt\0octet\0seek\0" "5"); data(1, "-you", 4);
    ASK("\0\1/readwrite/server_check.txt\0octet\0blksize\0" "512"); CHECK(whole(512, 1) == 1 && total == 9 && !memcmp(got, "hello-you", 9));
    ASK("\0\2/readwrite/b\0octet\0blksize\0" "8\0wsize\0" "2"); data(1, "12345678", 8); CHECK(!answered); data(3, "x", 1); CHECK(answered == 4 && answer[3] == 1);
    data(2, "abcdefgh", 8); CHECK(answered == 4 && answer[3] == 2); data(3, "", 0); CHECK(answered == 4 && answer[3] == 3);
    ASK("\0\1/readwrite/b\0octet\0blksize\0" "8"); CHECK(whole(8, 1) == 3 && total == 16);
    ASK("\0\2/readonly/firmware/image/a\0octet"); CHECK(answer[1] == 5 && answer[3] == 2);
    ASK("\0\2/readwrite/c\0octet\0seek\0" "1048570"); data(1, "1234567890", 10); CHECK(answer[1] == 5 && answer[3] == 3);
    ASK("\0\2/readwrite/c\0octet\0seek\0" "1048577"); CHECK(answer[1] == 5 && answer[3] == 3);
    for (int i = 0; i < 14; ++i) {char q[] = "\0\2/readwrite/nA\0octet"; q[14] = (char)('A' + i); ask(q, sizeof q); data(1, "z", 1); CHECK(answer[1] == (i < 10 ? 4 : 5));}
    // more transfers than places: the oldest is given up
    for (uint32_t p = 1; p < 7; ++p) {static const uint8_t q[] = "\0\1/readwrite/b\0octet"; modem_files_request(&f, 0, 100 + p, q, sizeof q);}
    unsigned used = 0; for (unsigned i = 0; i < MODEM_FILES_TRANSFERS; ++i) {used += f.transfer[i].used; CHECK(f.transfer[i].peer > 102);} CHECK(used == 4);
    // damaged: cut anywhere, bad numbers, a long name
    static const char full[] = "\0\1/readonly/firmware/modem_pr/a.mbn\0octet\0blksize\0" "100\0wsize\0" "3";
    for (uint32_t n = 1; n < sizeof full; ++n) ask(full, n);
    ASK("\0\1/readwrite/b\0octet\0blksize\0" "7"); CHECK(answer[3] == 8); ASK("\0\1/readwrite/b\0octet\0blksize\0" "99999999999999999999"); CHECK(answer[3] == 8);
    ASK("\0\1/readwrite/b\0octet\0wsize\0" "0"); CHECK(answer[3] == 8); ASK("\0\1/readwrite/b\0octet\0rsize\0" "-1"); CHECK(answer[3] == 8); ASK("\0\1/readwrite/b\0netascii"); CHECK(answer[3] == 4);
    ASK("\0\3/readwrite/b\0octet"); CHECK(!answered);
    char *lengthy = malloc(400); memset(lengthy, 'x', 400); memcpy(lengthy, "\0\1/readonly/firmware/", 21); memcpy(lengthy + 393, "\0octet", 7); ask(lengthy, 400); CHECK(answer[3] == 2); free(lengthy);
    char row[300]; for (unsigned i = 0; i < 3; ++i) CHECK(modem_files_row(&f, i, row, sizeof row) > 0 && modem_files_row(&f, i, row, 12) == 11); CHECK(!modem_files_row(&f, 3, row, sizeof row));
    for (unsigned i = 0; i < MODEM_FILES_TRANSFERS; ++i) modem_files_free(&f.transfer[i].file);
    for (unsigned i = 0; i < MODEM_FILES_KEPT; ++i) modem_files_free(&f.kept[i].file);
    modem_files_free(&f.last.file);
    printf("modem files: %s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
