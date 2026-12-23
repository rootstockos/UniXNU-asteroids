// The register code of ThreadCounters.c and the guard of thread-counters.patch at EL1 in QEMU (run.sh here). HYP: with a stand-in
// hypervisor below. A refused register has to end in a status, with an exception that the guard takes, and nothing of ours left on.
#include <stdbool.h>
#include <stdint.h>
#include "../../../ThreadCounters.h"
typedef struct { uint64_t x[22], pc; } arm_saved_state_t;
typedef uint64_t register_t;
#define get_saved_state_pc(s) ((s)->pc)
#define set_saved_state_pc(s, v) ((s)->pc = (v))
#define HAS_SET_SAVED_STATE_PC 1
#include "guard.inc"                                 // lab_msr_range and lab_msr_refused, cut out of the patch
uint32_t lab_counts_setup(const uint16_t events[COUNTS_EVENTS], uint64_t found[2]);
uint32_t lab_counts_try(const uint16_t events[COUNTS_EVENTS], uint64_t found[2]);
uint32_t lab_counts_stop(const uint16_t events[COUNTS_EVENTS], const uint64_t found[2]);
void lab_counts_read(uint32_t values[COUNTS_VALUES]);
extern const char lab_counts_first[], lab_counts_last[], lab_counts_refused[];
void run_app(uint64_t turns), hyp(uint64_t what, uint64_t value);
extern uint64_t answer, refusals;
static unsigned traps, other, failed;

static void put(char c) { *(volatile uint32_t *)0x09000000 = c; }
static void say(const char *s) { while (*s) put(*s++); }
static void number(uint64_t v) { char b[21]; int n = 0; do b[n++] = '0' + v % 10; while (v /= 10); while (n) put(b[--n]); }
static void hex(uint64_t v) { for (int i = 60; i >= 0; i -= 4) put("0123456789abcdef"[v >> i & 15]); }
#define CHECK(x) do { if (!(x)) { say("line "); number(__LINE__); say(": " #x "\n"); failed = 1; } } while (0)
void unexpected(uint64_t esr, uint64_t pc) { say("UNEXPECTED exception, esr "); hex(esr); say(" pc "); hex(pc); put('\n'); for (;;) __asm__("mov x0, #0x18\n ldr x1, =0x20023\n hlt #0xf000" ::: "x0", "x1"); }
void el1_trap(arm_saved_state_t *state, uint64_t esr) {        // as sleh_synchronous with the patch
    const unsigned class = esr >> 26 & 63;
    ++traps;
    if ((class == 0 || class == 0x18) && lab_msr_refused(state)) return;
    ++other; unexpected(esr, state->pc);
}
#define GET(r) ({ uint64_t v; __asm__ volatile("mrs %0, " r : "=r"(v)); v; })
#define SET(r, v) __asm__ volatile("msr " r ", %0\n isb" :: "r"((uint64_t)(v)))
static const uint16_t *const where = counts_groups[0].events, *const often = counts_groups[1].events;

static void counting(void) {
    uint64_t found[2];
    uint32_t a[COUNTS_VALUES], b[COUNTS_VALUES];
    SET("PMCNTENCLR_EL0", 0xffffffff); SET("PMINTENCLR_EL1", 0xffffffff); SET("PMCR_EL0", 0);
    SET("PMEVCNTR0_EL0", 0xffffffff - 50000);                  // the instruction counter wraps in the middle
    CHECK(lab_counts_setup(often, found) == COUNTS_READY && traps == 0);
    lab_counts_read(a);
    for (volatile int i = 0; i < 100000; ++i) {}
    lab_counts_read(b);
    CHECK(b[0] == a[0] && b[6] == a[6]);                       // the kernel's own instructions and cycles do not count
    run_app(100000);
    lab_counts_read(b);
    const uint32_t n = b[0] - a[0];
    CHECK(b[0] < a[0] && n >= 200000 && n < 200010 && b[6] != a[6]);
    say("  app loop of 200000 instructions counted as "); number(n); say(", across a wrap\n");
    CHECK(lab_counts_stop(often, found) == COUNTS_READY && GET("PMCR_EL0") == found[0] && GET("PMCNTENSET_EL0") == found[1]);
    // both groups, one after the other
    CHECK(lab_counts_setup(where, found) == COUNTS_READY && (GET("PMEVTYPER5_EL0") & 0xffff) == 0x4005);
    SET("PMEVTYPER2_EL0", 0x11);                               // somebody changes a setting
    CHECK(lab_counts_stop(where, found) == COUNTS_CHANGED && GET("PMCNTENSET_EL0") == 0);
    // what was running before
    SET("PMCNTENSET_EL0", 1ull << 31); SET("PMCR_EL0", 1);     // the cycle counter alone: taken over and given back
    CHECK(lab_counts_setup(where, found) == COUNTS_READY && lab_counts_stop(where, found) == COUNTS_READY);
    CHECK(GET("PMCNTENSET_EL0") == 1ull << 31 && (GET("PMCR_EL0") & 1));
    SET("PMCNTENSET_EL0", 2);                                  // an event counter that counts: somebody else's
    const uint64_t type = GET("PMEVTYPER1_EL0");
    CHECK(lab_counts_setup(often, found) == COUNTS_BUSY && GET("PMCNTENSET_EL0") == (1ull << 31 | 2) && GET("PMEVTYPER1_EL0") == type);
    SET("PMCR_EL0", 0);                                        // enabled but off: left over, not in use
    CHECK(lab_counts_setup(often, found) == COUNTS_READY && lab_counts_stop(often, found) == COUNTS_READY && GET("PMCNTENSET_EL0") == (1ull << 31 | 2));
    SET("PMINTENSET_EL1", 1);
    CHECK(lab_counts_setup(often, found) == COUNTS_BUSY);
    SET("PMINTENCLR_EL1", 1); SET("PMCNTENCLR_EL0", 0xffffffff);
    CHECK(traps == 0);
}
// Asks for a set-up under a hypervisor's rule: the status, with exceptions only if one is due (the set-up's and at most one of its way back).
static uint32_t asked(bool refused) {
    uint64_t found[2] = {0, 0};
    const unsigned before = traps;
    const uint32_t status = lab_counts_try(where, found);
    const unsigned n = traps - before;
    if (refused ? n < 1 || n > 2 : n != 0) { say("  exceptions: "); number(n); put('\n'); failed = 1; }
    return status;
}
// With everything given again: nothing of ours was left on, and it works.
static void clean(void) {
    CHECK(GET("PMCR_EL0") >> 0 & 1 ? 0 : 1);
    CHECK(asked(false) == COUNTS_READY);
    const uint64_t off[2] = {GET("PMCR_EL0") & ~1ull, 0};
    CHECK(lab_counts_stop(where, off) == COUNTS_READY);
}
int main(void) {
    lab_msr_range[0] = (uintptr_t)lab_counts_first; lab_msr_range[1] = (uintptr_t)lab_counts_last; lab_msr_range[2] = (uintptr_t)lab_counts_refused;
#ifdef NO_PMU
    CHECK(asked(false) == COUNTS_ABSENT);                          // the ID register says so; nothing else is tried
    say("core without counters: ok\n");
#elif defined HYP
    enum { MDCR, READS, WRITES };
    const uint64_t n = GET("PMCR_EL0") >> 11 & 31;
    const uint64_t undefined = 0x02000000, trapped = 0x18ull << 26 | 1 << 25;
    counting();
    for (int kind = 0; kind < 2; ++kind) {
        answer = kind ? trapped : undefined;
        hyp(MDCR, n | 1 << 6); CHECK(asked(true) == COUNTS_REFUSED);                   // every counter register
        hyp(MDCR, n | 1 << 5); CHECK(asked(true) == COUNTS_REFUSED);                   // PMCR_EL0 alone
        hyp(MDCR, n); clean();
        for (int bit = 12; bit <= 17; ++bit) {                 // one kind of register at a time: counters, events, filter, cycles, on/off, interrupts
            hyp(READS, 1ull << bit); CHECK(asked(true) == COUNTS_REFUSED); hyp(READS, 0); clean();
            if (bit == 12 || bit == 15 || bit == 17) continue; // never written
            hyp(WRITES, 1ull << bit); CHECK(asked(true) == COUNTS_REFUSED); hyp(WRITES, 0); clean();
        }
    }
    hyp(READS, 1 << 12);                                       // refused after the set-up: the read ends, the values stay as they were
    static uint32_t v[COUNTS_VALUES] = {1, 2, 3, 4, 5, 6, 7};
    const unsigned so_far = traps;
    lab_counts_read(v); CHECK(traps == so_far + 1 && v[0] == 1 && v[6] == 7);
    hyp(READS, 0);
    answer = 0;
    const uint64_t before = refusals;
    hyp(MDCR, n | 1 << 6 | 1 << 5); CHECK(asked(false) == COUNTS_FEW && refusals > before);   // reads as 0, writes do nothing
    hyp(MDCR, 4); CHECK(asked(false) == COUNTS_FEW);               // four counters for EL1, the rest kept
    hyp(MDCR, n);
    SET("PMCNTENCLR_EL0", 0xffffffff); SET("PMCR_EL0", 0);
    CHECK(asked(false) == COUNTS_READY);                           // and with everything given again it works
    say("hypervisor that refuses: ok, "); number(traps); say(" refusals, no other exception\n");
#else
    counting();
    say("counters: ok\n");
#endif
    CHECK(!other);
    return failed;
}
