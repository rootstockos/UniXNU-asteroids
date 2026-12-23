/* cc -Wall -Wextra -Werror -o /tmp/mem_policy_host package/tests/mem_policy_host.c && /tmp/mem_policy_host */
#include "../MemPolicy.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    MemPolicy p = {MemTierHigh, 0};
    /* Falls only after the hold, and a busy window restarts it. */
    for (int i = 0; i < MemHoldWindows - 1; ++i) assert(mem_policy_step(&p, 0, 0, 0) == MemTierHigh);
    assert(mem_policy_step(&p, 0, 0, 600) == MemTierHigh);
    for (int i = 0; i < MemHoldWindows - 1; ++i) assert(mem_policy_step(&p, 0, 0, 0) == MemTierHigh);
    assert(mem_policy_step(&p, 0, 0, 0) == MemTierQuiet);
    /* Rises at once: load on either kind of core, a touch or a frame. */
    assert(mem_policy_step(&p, 0, 200, 0) == MemTierMid);
    assert(mem_policy_step(&p, 0, 0, 500) == MemTierHigh);
    p = (MemPolicy){0, 0}; assert(mem_policy_step(&p, 1, 0, 0) == MemTierHigh);
    p = (MemPolicy){0, 0}; assert(mem_policy_step(&p, 0, 800, 0) == MemTierHigh);
    /* The memlat L3 table of the phone's device tree. */
    static const uint32_t l3[] = {300000, 364800, 556800, 710400, 806400, 902400, 998400, 1094400, 1209600, 1363200, 1497600, 1516800, 1804800};
    const unsigned n = sizeof l3 / sizeof l3[0];
    assert(mem_policy_level(l3, n, MemTierHigh) == n - 1);
    assert(l3[mem_policy_level(l3, n, MemTierMid)] == 1209600);
    assert(l3[mem_policy_level(l3, n, MemTierQuiet)] == 710400);
    assert(mem_policy_level(l3, 1, MemTierQuiet) == 0 && mem_policy_level(l3, 0, MemTierHigh) == 0);
    puts("mem policy: ok");
    return 0;
}
