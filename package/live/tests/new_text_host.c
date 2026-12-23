// cc -o /tmp/t package/live/tests/new_text_host.c && /tmp/t: `live dmesg -f` against a ring like the kernel's (subr_log.c, log_dmesg).
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "new_text.inc"   // the function, cut out of LiveTool.m by the command in run.sh
enum { Ring = 131072 };
static char ring[Ring], now[Ring + 2], before[Ring + 2], sent[8 << 20], got[8 << 20];
static int at, wrote, have, seen;
static void put(const char *s) { for (; *s; ++s) { ring[at] = *s; at = (at + 1) % Ring; sent[wrote++] = *s; } }
static int copy(void) {
    int n = 0;
    for (int i = 0; i < Ring - 1; ++i) { char c = ring[(at + i) % Ring]; if (c) now[n++] = c; }
    if (!n || now[n - 1] != '\n') now[n++] = '\n';
    now[n++] = 0;
    return n;
}
static bool poll(void) {
    int n = copy();
    while (n && !now[n - 1]) --n;
    if (n && now[n - 1] == '\n') --n;
    int from = new_text(before, have, now, n);
    bool lost = from < 0;
    if (lost) from = 0;
    memcpy(got + seen, now + from, n - from); seen += n - from;
    memcpy(before, now, n); have = n;
    return !lost;
}
int main(void) {
    char line[200];
    srand(1);
    for (int i = 0, k = 0; i < 4000; ++i) {
        for (int lines = rand() % 12; lines > 0; --lines) {
            snprintf(line, sizeof line, "[%6d.%06d]: %.*s\n", k, rand() % 1000000, rand() % 120, "Sandbox: deny(1) file-write-create /private/var/tmp/nm_prof_dump.txt backboardd(71) and some more text to fill a row of the log up"); ++k;
            put(line);
        }
        if (rand() % 3 == 0) put("half a line ");   // a copy in the middle of a line
        assert(poll());
    }
    // Every byte once, over many turns of the ring. The kernel's copy leaves the newest byte out, and a newline before it waits too.
    assert(wrote > 10 * Ring && seen <= wrote && seen >= wrote - 2 && !memcmp(got, sent, seen));
    for (int i = 0; i < 4000; ++i) { snprintf(line, sizeof line, "[%d] flood of more than one whole buffer between two polls\n", i); put(line); }
    assert(!poll() && poll());
    puts("PASS new_text");
}
