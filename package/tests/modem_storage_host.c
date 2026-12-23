// SPDX-License-Identifier: MIT
// ModemStorage.c against messages as the modem sends them, and QcomScm.h's memory-sharing call against Linux's layout.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ModemStorage.h"
#include "QcomScm.h"
static int failed;
#define CHECK(x) do {if (!(x)) {++failed; printf("modem storage: FAILED line %d: %s\n", __LINE__, #x);}} while (0)
#define PA 0x9e000000u
enum {SHARED = 8192, SIZE = 4096};
static uint8_t *shared, *fs1;
static ModemStorage s;
static uint8_t out[MODEM_STORAGE_ANSWER];
static uint32_t answered;
static void ask(const uint8_t *bytes, uint32_t n) {   // from an exact copy, so that a read past the end shows
    uint8_t *exact = malloc(n ? n : 1);
    memcpy(exact, bytes, n);
    memset(out, 0xee, sizeof out);
    answered = modem_storage_answer(&s, exact, n, out);
    free(exact);
}
static uint8_t msg[256]; static uint32_t len;
static void begin(uint8_t message) {memset(msg, 0, sizeof msg); msg[1] = 0x34; msg[2] = 0x12; msg[3] = message; len = 7;}
static void field(uint8_t type, const void *v, uint32_t n) {msg[len] = type; msg[len + 1] = (uint8_t)n; memcpy(msg + len + 3, v, n); len += 3 + n; msg[5] = (uint8_t)(len - 7);}
static void send(void) {ask(msg, len);}
static int error(void) {return answered < 14 || out[7] != 2 ? -1 : out[10] ? out[12] : 0;}
static uint32_t open_path(const char *path, uint32_t n) {
    uint32_t id = 0;
    begin(1); field(1, path, n); send();
    if (!error() && answered == 21 && out[14] == 0x10 && out[15] == 4) memcpy(&id, out + 17, 4);
    return id;
}
static int move(uint32_t id, uint8_t write, uint32_t count, const uint32_t *pieces) {
    uint8_t v[128] = {(uint8_t)count};
    const uint8_t sync = 0;
    memcpy(v + 1, pieces, count * 12);
    begin(3); field(1, &id, 4); field(2, &write, 1); field(3, v, 1 + count * 12); field(4, &sync, 1); send();
    return error();
}
int main(void) {
    shared = malloc(SHARED); fs1 = malloc(SIZE);
    for (unsigned i = 0; i < SIZE; ++i) fs1[i] = (uint8_t)(i / 512 + 1);
    memset(shared, 0xaa, SHARED);
    s.shared = shared; s.shared_pa = PA; s.shared_bytes = SHARED;
    s.file[0].data = fs1; s.file[0].bytes = SIZE;
    // open: with and without the ending zero; unknown and absent ones
    CHECK(open_path("/boot/modem_fs1", 15) == 1 && open_path("/boot/modem_fs1", 16) == 1 && s.file[0].opened == 2);
    CHECK(out[0] == 2 && out[1] == 0x34 && out[2] == 0x12 && out[3] == 1 && out[5] == answered - 7);
    CHECK(!open_path("/boot/modem_fs2", 15) && error() == 3 && !open_path("/boot/modem_fs", 14) && !open_path("/boot/modem_fs11", 16));
    CHECK(!open_path("ssd\x01", 4) && !strcmp(s.unknown, "ssd."));
    // the buffer
    uint32_t id = 1, size = SHARED; uint64_t at = 0;
    begin(4); field(1, &id, 4); field(2, &size, 4); send();
    CHECK(!error() && answered == 25 && out[14] == 0x10 && out[15] == 8); memcpy(&at, out + 17, 8); CHECK(at == PA);
    size++; begin(4); field(1, &id, 4); field(2, &size, 4); send(); CHECK(error() == 3 && answered == 14);
    // reads: two pieces; past the end gives zeros
    const uint32_t two[6] = {1, PA, 1, 3, PA + 1024, 2};
    CHECK(!move(1, 0, 2, two) && shared[0] == 2 && shared[511] == 2 && shared[512] == 0xaa && shared[1024] == 4 && shared[2047] == 5 && shared[2048] == 0xaa);
    const uint32_t end[3] = {7, PA, 2}, beyond[3] = {0xffffffff, PA, 1};
    CHECK(!move(1, 0, 1, end) && shared[0] == 8 && shared[512] == 0 && shared[1023] == 0 && shared[1024] == 4);
    CHECK(!move(1, 0, 1, beyond) && shared[0] == 0 && s.past_end == 2 && s.file[0].read == 6);
    // writes: into the copy; never past its end, and then none of the pieces
    memset(shared, 0x55, 1024);
    const uint32_t w[3] = {2, PA, 2}, bad[6] = {0, PA, 1, 7, PA, 2};
    CHECK(!move(1, 1, 1, w) && fs1[1023] == 2 && fs1[1024] == 0x55 && fs1[2047] == 0x55 && fs1[2048] == 5 && s.file[0].written == 2);
    CHECK(move(1, 1, 2, bad) == 3 && fs1[0] == 1 && fs1[SIZE - 1] == 8);
    // addresses outside the buffer, sizes that overflow, wrong ids and shapes
    const uint32_t outside[4][3] = {{0, PA - 512, 1}, {0, PA + SHARED - 511, 1}, {0, PA, 17}, {0, PA + 512, 0xffffffff}};
    for (unsigned i = 0; i < 4; ++i) CHECK(move(1, 0, 1, outside[i]) == 1 && move(1, 1, 1, outside[i]) == 1);
    CHECK(move(0, 0, 1, w) == 1 && move(5, 0, 1, w) == 1 && move(2, 0, 1, w) == 3 && move(1, 2, 1, w) == 1);
    begin(3); field(1, &id, 4); field(2, "", 1); field(3, "\2", 1); send(); CHECK(error() == 1);
    // close, device error, unknown message, other types, cut short
    begin(2); field(1, &id, 4); send(); CHECK(!error() && answered == 14);
    begin(5); field(1, &id, 4); send(); CHECK(!error() && answered == 18 && out[14] == 0x10 && out[15] == 1 && out[17] == 0);
    begin(9); send(); CHECK(error() == 94);
    begin(1); msg[0] = 2; send(); CHECK(!answered);
    begin(1); field(1, "/boot/modem_fs1", 15);
    for (uint32_t n = 0; n < len; ++n) {ask(msg, n); CHECK(!answered);}
    msg[8] = 200; send(); CHECK(error() == 1);   // a field longer than the message
    // files: refused, names kept once
    ModemFiles f = {0};
    static const uint8_t rrq[] = "\0\1/readonly/a.mbn\0octet", wrq[] = "\0\2/readwrite/b\0octet";
    CHECK(modem_files_answer(&f, rrq, sizeof rrq, out) == 19 && out[1] == 5 && out[3] == 1 && !strcmp((char *)out + 4, "file not found") && !out[18]);
    modem_files_answer(&f, rrq, sizeof rrq, out); modem_files_answer(&f, wrq, sizeof wrq, out);
    CHECK(f.reads == 2 && f.writes == 1 && !strcmp(f.name[0], "/readonly/a.mbn") && !strcmp(f.name[1], ">/readwrite/b") && !f.name[2][0]);
    CHECK(!modem_files_answer(&f, (const uint8_t *)"\0\4\0\1", 4, out) && !modem_files_answer(&f, rrq, 3, out));
    uint8_t *longest = malloc(300); memset(longest, 'x', 300); longest[0] = 0; longest[1] = 1;
    CHECK(modem_files_answer(&f, longest, 300, out) == 19 && strlen(f.name[2]) == 63); free(longest);
    // the radio
    uint8_t r[16]; uint16_t t = 0; uint32_t mode = 99;
    CHECK(modem_radio_request(0, 1, r) == 7 && !memcmp(r, "\0\1\0\x2d\0\0\0", 7));
    CHECK(modem_radio_request(1, 2, r) == 11 && !memcmp(r, "\0\2\0\x2e\0\4\0\1\1\0\1", 11));
    static const uint8_t got[] = {2, 1, 0, 0x2d, 0, 11, 0, 2, 4, 0, 0, 0, 0, 0, 1, 1, 0, 1}, no[] = {2, 2, 0, 0x2e, 0, 7, 0, 2, 4, 0, 1, 0, 60, 0};
    CHECK(!modem_radio_answer(got, sizeof got, &t, &mode) && t == 1 && mode == 1);
    CHECK(modem_radio_answer(no, sizeof no, &t, &mode) == 60 && t == 2 && modem_radio_answer(no, 9, &t, &mode) == -1);
    // the sharing call, as Linux's qcom_scm_assign_mem lays it out
    uint64_t x[6]; uint32_t table[QCOM_SCM_SHARE_BYTES / 4]; const uint64_t T = 0x9dc00000;
    qcom_scm_share(x, table, T, PA, 0x280000);
    CHECK(x[0] == 0x42000c16 && x[1] == 0x1117 && x[2] == T + 64 && x[3] == 16 && x[4] == T && x[5] == T + 256);
    uint64_t q[QCOM_SCM_SHARE_BYTES / 8]; memcpy(q, table, sizeof q);
    CHECK(table[0] == 3 && q[8] == PA && q[9] == 0x280000 && table[32] == 3 && table[33] == 6 && table[38] == 15 && table[39] == 6);
    CHECK(q[32] == 4 && q[33] == T + 128 && q[34] == 48 && !q[35]);
    for (unsigned i = 34; i < 38; ++i) CHECK(!table[i] && !table[i + 6]);
    free(shared); free(fs1);
    printf("modem storage: %s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
