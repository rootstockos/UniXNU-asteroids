// SPDX-License-Identifier: BSD-2-Clause-Patent
// The saved clock over several starts of a pretended phone: the kernel's half (native_rtc_offset_*, out of the patched kern_exec.c) and the
// platform's (ArmDTPlatform.cpp), both as they are built, with a counter that can be read wrongly. Time is the test's own.
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <string>

// ---- the pretended phone
static int64_t now;                                     // the real time; everything else follows it
static int64_t started, counter_zero;                   // when this start began, when the counter began to count
static std::function<uint64_t(uint64_t)> misread;       // what a reading makes of the right counter
static int64_t calendar_base;                           // calendar - now
static bool file_there; static std::string file; static int64_t file_time;
static int writes; static std::string said;
static int64_t calendar(void) { return now + calendar_base; }
static uint64_t uptime(void) { return (uint64_t)(now - started); }

// ---- what the two sources use
typedef uint64_t clock_sec_t; typedef uint32_t clock_nsec_t;
#define NSEC_PER_SEC 1000000000ull
static uint64_t mach_continuous_time(void) { return uptime() * NSEC_PER_SEC; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
struct IOLock {}; static IOLock the_lock;
static bool held;
static void IOLockLock(IOLock *) { if (held) abort(); held = true; }
static void IOLockUnlock(IOLock *) { if (!held) abort(); held = false; }
static void note(const char *format, ...) { char line[300]; va_list a; va_start(a, format); vsnprintf(line, sizeof line, format, a); va_end(a); said += line; }
#define IOLog note
struct IORTC { void getUTCTimeOfDay(clock_sec_t *s, clock_nsec_t *n) { uint64_t c = (uint64_t)(now - counter_zero); *s = misread ? misread(c) : c; *n = 0; }
               void setUTCTimeOfDay(clock_sec_t, clock_nsec_t) { abort(); } };
static IORTC the_rtc;
struct ArmDTPlatform { void getUTCTimeOfDay(clock_sec_t *, clock_nsec_t *); void setUTCTimeOfDay(clock_sec_t, clock_nsec_t); } platform;
extern "C" { volatile int32_t armdt_platform_rtc_stats[5]; int native_rtc_offset_store(int64_t offset); }
namespace { IORTC *gRTC; bool gRTCReadOnly; IORTC *rtcService(bool) { return gRTC; } }
#include "platform_state.inc"
#include "platform.inc"

#define FREAD 1
#define FWRITE 2
enum { UIO_WRITE, UIO_READ, UIO_SYSSPACE, IO_NOAUTH = 0, IO_UNIT = 0, MNT_WAIT = 0, O_CREAT = 0x200, O_TRUNC = 0x400, O_NOFOLLOW = 0x100 };
typedef int vfs_context_t; typedef int *vnode_t; static int the_vnode;
#define NULLVP nullptr
struct vnode_attr { struct timespec va_modify_time; };
#define VATTR_INIT(a) memset(a, 0, sizeof *(a))
#define VATTR_WANTED(a, f) (void)(a)
#define VATTR_IS_SUPPORTED(a, f) 1
#define vfs_context_kernel() 0
#define vfs_context_ucred(c) 0
#define vfs_context_proc(c) 0
static int vnode_open(const char *path, int how, int, int, vnode_t *vp, int) {
    if (strcmp(path, "/private/var/db/unixnu-rtc-offset")) abort();
    if (!file_there && !(how & O_CREAT)) return ENOENT;
    if (how & O_TRUNC) file.clear();
    file_there = true; *vp = &the_vnode; return 0;
}
static int vnode_close(vnode_t, int, int) { return 0; }
static int vnode_getattr(vnode_t, struct vnode_attr *a, int) { a->va_modify_time.tv_sec = file_time; return 0; }
static int VNOP_FSYNC(vnode_t, int, int) { return 0; }
static int vn_rdwr(int way, vnode_t, char *text, int size, int, int, int, int, int *resid, int) {
    if (way == UIO_WRITE) { file.assign(text, (size_t)size); file_time = calendar(); ++writes; *resid = 0; return 0; }
    size_t n = file.size() < (size_t)size ? file.size() : (size_t)size; memcpy(text, file.data(), n); *resid = size - (int)n; return 0;
}
static int scnprintf(char *to, size_t size, const char *format, ...) { va_list a; va_start(a, format); int n = vsnprintf(to, size, format, a); va_end(a); if (n >= (int)size) abort(); return n; }
static const char *in_text(const char *text, size_t size) { return (const char *)memchr(text, '\n', strnlen(text, size)); }
#define strnstr(text, what, size) in_text(text, size)
static void clock_set_calendar_microtime(clock_sec_t to, uint32_t) { calendar_base = (int64_t)to - now; platform.setUTCTimeOfDay(to, 0); }
#define printf note
#include "kernel.inc"
#undef printf

// ---- a start: the restore after 2 s, the network's time after 32 s (as in the phone's logs), and what must be true
static int failed;
static void check(bool right, const char *what) { if (!right) { fprintf(stderr, "WRONG: %s | calendar %+lld s, file \"%s\", said \"%s\"\n", what, (long long)calendar_base, file.c_str(), said.c_str()); failed = 1; } }
static void boot(void) {
    gRTC = &the_rtc; gRTCReadOnly = true; gRTCOffsetRestored = false; gRTCOffset = 0; gRTCLock = &the_lock;
    forget_platform(); forget_kernel();
    started = now; writes = 0; said.clear(); now += 2;
    clock_sec_t s; clock_nsec_t n; platform.getUTCTimeOfDay(&s, &n); calendar_base = (int64_t)s - now;
    native_rtc_offset_restore();
}
static void network(void) { now = started + 32; if (calendar_base < -1 || calendar_base > 1) clock_set_calendar_microtime((clock_sec_t)now, 0); }
static void always_network(void) { now = started + 32; clock_set_calendar_microtime((clock_sec_t)now, 0); }
static void off(int64_t seconds) { now += seconds; misread = nullptr; }
static int64_t right(void) { return counter_zero; }
static bool saved_is(int64_t offset) { long long v = 0; return sscanf(file.c_str(), "%lld", &v) == 1 && v >= offset - 1 && v <= offset + 1; }
static int lines(void) { int n = 0; for (char c : file) n += c == '\n'; return n; }
static void phone(void) {       // a phone whose clock was set once: the counter is at 1,184,000 s, the file is a day old
    now = 1798000000; counter_zero = now - 1184000 + 86400; file_there = false; misread = nullptr;
    boot(); always_network(); off(86400 - 32);
}
static bool good(void) { return calendar_base >= -1 && calendar_base <= 1; }

int main(void) {
    phone(); check(saved_is(right()) && lines() == 1, "the first start saves the difference");
    boot(); check(good() && !writes, "an ordinary start has the right time before the network"); always_network(); check(!writes, "and writes nothing");

    // The start of 24 December: right at the restore, the lowest byte alone when the network's time came.
    phone(); boot(); misread = [](uint64_t c) { return c & 0xff; }; always_network();
    check(good() && saved_is(right()) && !writes, "counter 1 at the set: not saved"); check(said.find("offset not taken") != std::string::npos, "and said");
    off(3600); boot(); check(good(), "the start after it is right, not two weeks ahead");

    // The same byte at the restore too: it goes on with the uptime, so only the file's own time shows it.
    for (int64_t shift = 0; shift < 512; ++shift) {
        phone(); now += shift; misread = [](uint64_t c) { return c & 0xff; }; boot();
        check(calendar_base <= 1, "lowest byte: before the network never ahead"); always_network(); check(good(), "lowest byte: the network's time wins");
        check(saved_is(right()), "lowest byte: the good difference stays"); off(3600); boot(); check(good(), "lowest byte: the start after it is right");
        check(lines() == 1, "lowest byte: and the doubtful line is gone");
        // twice in a row, and again weeks later
        phone(); for (int i = 0; i < 2; ++i) { now += shift; misread = [](uint64_t c) { return c & 0xff; }; boot(); check(calendar_base <= 1, "lowest byte, twice: never ahead"); always_network(); now += 60; }
        off(60); boot(); check(good(), "lowest byte, twice: right after it"); off(20 * 86400);
        misread = [](uint64_t c) { return c & 0xff; }; boot(); always_network(); off(60); boot(); check(good(), "lowest byte, weeks later: right after it");
    }
    // Wrong at the restore only.
    for (uint64_t value : {0ull, 1ull, 227ull}) {
        phone(); misread = [value](uint64_t) { return value; }; boot(); check(calendar_base <= 1, "wrong at the restore: not ahead"); misread = nullptr; always_network();
        check(good() && saved_is(right()), "wrong at the restore: the good difference stays"); off(3600); boot(); check(good(), "wrong at the restore: right after it");
    }
    // A counter that stands: at a small and at an ordinary value.
    for (uint64_t value : {1ull, 1184000ull}) {
        phone(); misread = [value](uint64_t) { return value; }; boot(); check(calendar_base <= 1, "standing counter: not ahead"); always_network();
        check(good() && saved_is(right()), "standing counter: not saved over the good one"); off(3600); boot(); check(good(), "standing counter: right after it");
    }
    // A counter that did start again (empty battery): as good as before, without a network too.
    for (bool online : {true, false}) {
        phone(); int64_t before = file_time; now += 7200; counter_zero = now - 20; boot(); check(calendar() >= before && calendar_base <= 1, "restarted counter: goes on from the file's time");
        if (online) { always_network(); check(good() && lines() == 2, "restarted counter: the new difference is beside the old one"); }
        int64_t last = calendar(); off(3600); boot();
        check(online ? good() : calendar() >= last + 3600, "restarted counter: the start after it goes on with it"); check(native_rtc_offset_status[0] == -2, "and says so");
        if (online) { always_network(); off(40 * 86400); boot(); check(calendar_base <= 1, "restarted counter, long after: not ahead"); always_network(); check(good() && saved_is(right()) && lines() == 1, "and saved for good"); off(60); boot(); check(good(), "and right"); }
    }
    // The rule there was already: the clock never goes back behind the file.
    phone(); file_time = now + 500; boot(); check(calendar() == file_time, "too early: the file's time");
    // A file that put the clock ahead (from a kernel before this one) is put right by the network at once.
    phone(); file = std::to_string(right() + 1184000) + "\n"; boot(); check(calendar_base > 1000000, "wrong file: ahead"); network(); check(good() && saved_is(right()) && lines() == 1, "wrong file: right with the network");
    // A clock set by hand, without a network, stays over a start, days later too.
    for (int64_t by : {86400ll, -7200ll}) { phone(); boot(); now += 300; clock_set_calendar_microtime((clock_sec_t)(now + by), 0); off(5 * 86400); boot(); check(calendar_base >= by - 1 && calendar_base <= by + 1, "set by hand: stays"); }
    // Weeks of uptime, the counter 50 millionths slow.
    phone(); boot(); now += 30 * 86400; misread = [](uint64_t c) { return c - 130; }; clock_set_calendar_microtime((clock_sec_t)now, 0); check(writes == 1 && good(), "slow counter after a month: saved");
    // Files that are none.
    for (const char *text : {"", "x\n", "12x\n", "-\n", "1234567890123456789\n"}) { phone(); file = text; boot(); always_network(); check(good() && saved_is(right()) && lines() == 1, "no number: saved anew"); }
    if (!failed) puts("saved clock: ok");
    return failed;
}
