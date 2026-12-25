// The text of kern.audio_plays (../AudioPlays.h).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
static int scnprintf(char *text, size_t size, const char *format, ...) {      // the kernel's: what was written, not what was wanted
    if (!size) return 0;
    va_list a; va_start(a, format); const int n = vsnprintf(text, size, format, a); va_end(a);
    return n >= (int)size ? (int)size - 1 : n;
}
#include "../AudioPlays.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "audio_plays_host.c:%d: %s\n%s\n", __LINE__, #x, text); exit(1); } } while (0)
static void play(ShengAudioVolume *v, uint32_t start, uint32_t end, uint32_t mix, uint32_t out, int32_t db) {
    const uint32_t s = v->plays++ % SHENG_AUDIO_VOLUME_PLAYS;
    v->play[s].start_ms = start; v->play[s].end_ms = end; v->play[s].peak_mix = mix; v->play[s].peak_out = out; v->play[s].millidb = db;
}
int main(void) {
    static ShengAudioVolume v;
    static ShengAudioTiming t;
    char text[1700];
    v.millidb = -24348; v.muted = 1;
    CHECK(audio_plays_text(&v, &t, text, sizeof text) == (int)strlen(text) && !strcmp(text, "plays 0 volume -24348 muted"));
    v.muted = 0; t.loud[0].written_ms = 142900; t.loud[0].heard_ms = 143242;
    play(&v, 142888, 143465, 9589, 427, -27012); play(&v, 150000, 0, 0, 0, -24348);          // a sound, and one still playing
    audio_plays_text(&v, &t, text, sizeof text);
    CHECK(!strcmp(text, "plays 2 volume -24348\n1: 142888 + 577 ms, 9589 > 427 at -27012\n2: 150000 + -1 ms, 0 > 0 at -24348"
                        "\nloudest of 1: written 142900, heard 143242"));                     // silence has no loudest sample
    for (uint32_t i = 3; i <= 25; ++i) play(&v, i * 1000, i * 1000 + 5, i, 1, 0);             // the last ten, oldest first
    CHECK(audio_plays_text(&v, &t, text, sizeof text) == (int)strlen(text));
    CHECK(strstr(text, "plays 25 ") == text && strstr(text, "\n16: 16000 + 5 ms, 16 > 1 at 0\n17: ") && !strstr(text, "\n15: "));
    CHECK(strstr(text, "\n25: 25000 + 5 ms, 25 > 1 at 0\nloudest of 23: written ") && !strstr(text, "loudest of 22"));
    for (uint32_t i = 0; i < 13; ++i) {
        const uint32_t n = i % 8;
        t.set[n].ms = 100 + i; t.set[n].heard_ms = 400 + i; t.set[n].millidb = i == 11 ? -18000 : 0; t.set[n].muted = i == 12; ++t.sets;
        t.hold[n].ms = 600 + i; t.hold[n].from_ms = 900 + i; t.hold[n].millidb = i == 11 ? -24348 : 0; t.hold[n].back = i == 12; ++t.holds;
    }
    audio_plays_text(&v, &t, text, sizeof text);
    CHECK(strstr(text, "\nset 10: ") && !strstr(text, "\nset 9: ") && strstr(text, "\nhold 10: ") && !strstr(text, "\nhold 9: "));
    CHECK(strstr(text, "\nset 12: at 111 to -18000, written up to 411\nset 13: at 112 to 0 muted, written up to 412\nhold 10: "));
    CHECK(strstr(text, "\nhold 12: at 611 by a sound, -24348 from 911\nhold 13: at 612 by a rise, 0 from 912"));
    memset(&t, 0xff, sizeof t); t.sets = t.holds = 4000000007u; for (unsigned i = 0; i < 8; ++i) t.set[i].millidb = t.hold[i].millidb = INT32_MIN;
    memset(&v, 0xff, sizeof v); v.plays = 4000000007u;                                         // the longest numbers fit
    for (unsigned i = 0; i < SHENG_AUDIO_VOLUME_PLAYS; ++i) { v.play[i].start_ms = 4000000000u; v.play[i].end_ms = 1; v.play[i].millidb = INT32_MIN; }
    v.millidb = INT32_MIN;
    const int n = audio_plays_text(&v, &t, text, sizeof text);
    CHECK(n == (int)strlen(text) && n < (int)sizeof text - 1 && strstr(text, "\n4000000007: "));
    char small[40]; memset(small, 'x', sizeof small);                                         // too small a buffer: cut, not passed
    CHECK(audio_plays_text(&v, &t, small, sizeof small - 1) == 38 && small[38] == 0 && small[39] == 'x');
    printf("audio plays: ok (longest %d of %zu bytes)\n", n, sizeof text);
    return 0;
}
