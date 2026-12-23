/* sh package/tests/ddr_vote.sh: the CPUs' DDR request word by word, and that a planted mistake is seen. */
#include "DdrVote.h"
#include <stdio.h>
#include <string.h>

static int failed;
#define CHECK(x) do {if (!(x)) {printf("line %d: %s\n", __LINE__, #x); failed = 1;}} while (0)
enum {SH0 = 0x50000, MC0 = 0x50008, ACV = 0x50010};
static const uint32_t address[3] = {SH0, MC0, ACV};

static int is(const DdrRequest *r, unsigned i, uint32_t a, uint32_t v) {return r->address[i] == a && r->value[i] == v;}

int main(void) {
    const uint32_t vote = DDR_VALID | 0x123u << 14 | 0x123;
    const uint32_t apart[2] = {vote | DDR_COMMIT, vote | DDR_COMMIT}, together[2] = {vote, vote | DDR_COMMIT};   /* SH0 and MC0 in two VCDs, in one */
    DdrRequest r;

    /* off, never on: today's two commands in every tier, whatever the VCDs */
    for (unsigned tier = 0; tier < 3; ++tier) CHECK(ddr_acv(0, tier, 0) == 0);
    for (unsigned v = 0; v < 27; ++v) {
        const uint8_t vcd[3] = {(uint8_t)(v % 3), (uint8_t)(v / 3 % 3), (uint8_t)(v / 9)};
        for (unsigned drv = 2; drv < 4; ++drv) {
            const QcomRscLayout l = qcom_rsc_layout(drv << 16);
            QcomRpmhWrite now[20], before[20];
            memset(now, 0, sizeof now); memset(before, 0, sizeof before);
            ddr_request(&r, address, apart, vcd, 0);
            CHECK(ddr_writes(&l, 0, &r, now, 20) == 12 && qcom_rpmh_active_request(&l, 0, address, apart, 2, before, 20) == 12);
            CHECK(!memcmp(now, before, sizeof now));
        }
        /* on: the rules of tcs_list_gen, for any VCDs */
        ddr_request(&r, address, v % 3 == v / 3 % 3 ? together : apart, vcd, AcvOn | AcvPerf);
        CHECK(r.count == 3);
        unsigned seen = 0;
        for (unsigned i = 0; i < 3; ++i) {
            const unsigned b = (r.address[i] - SH0) / 8, next = i < 2 ? (r.address[i + 1] - SH0) / 8 : 3;
            seen |= 1u << b;
            CHECK(next == 3 || vcd[b] < vcd[next] || (vcd[b] == vcd[next] && b < next));
            const int last = next == 3 || vcd[b] != vcd[next];
            CHECK(!!(r.value[i] & DDR_COMMIT) == last && (r.wait >> i & 1) == (unsigned)last);
            CHECK((r.value[i] & ~DDR_COMMIT) == (b == 2 ? 0x20000003u : vote));
        }
        CHECK(seen == 7);
    }

    /* the words, written out: ACV with MC0, and each on its own */
    const uint8_t shared[3] = {1, 0, 0}, own[3] = {0, 1, 2}, one[3] = {4, 4, 4};
    ddr_request(&r, address, apart, shared, ddr_acv(1, MemTierHigh, 0));
    CHECK(is(&r, 0, MC0, 0x2048c123) && is(&r, 1, ACV, 0x60000003) && is(&r, 2, SH0, 0x6048c123) && r.wait == 6);
    ddr_request(&r, address, apart, own, ddr_acv(1, MemTierHigh, AcvOn));
    CHECK(is(&r, 0, SH0, 0x6048c123) && is(&r, 1, MC0, 0x6048c123) && is(&r, 2, ACV, 0x60000003) && r.wait == 7);
    ddr_request(&r, address, together, one, ddr_acv(1, MemTierHigh, 0));
    CHECK(is(&r, 0, SH0, 0x2048c123) && is(&r, 1, MC0, 0x2048c123) && is(&r, 2, ACV, 0x60000003) && r.wait == 4);

    /* on, low: bit 0 stays. Off again: once back to bit 0, then two commands as before. Never 0 in a command. */
    CHECK(ddr_acv(1, MemTierMid, 3) == 1 && ddr_acv(1, MemTierQuiet, 3) == 1 && ddr_acv(1, MemTierQuiet, 0) == 1);
    for (unsigned tier = 0; tier < 3; ++tier) CHECK(ddr_acv(0, tier, 3) == 1 && ddr_acv(0, tier, 1) == 0);
    ddr_request(&r, address, apart, own, ddr_acv(0, MemTierHigh, 3));
    CHECK(r.count == 3 && is(&r, 2, ACV, 0x60000001));

    /* the registers: three commands with a response each, the waits of the request, and room for all of it */
    const QcomRscLayout l = qcom_rsc_layout(3u << 16);
    QcomRpmhWrite w[DdrWrites];
    ddr_request(&r, address, apart, shared, 3);
    CHECK(ddr_writes(&l, 0, &r, w, DdrWrites) == DdrWrites && DdrWrites == 15);
    CHECK(!ddr_writes(&l, 0, &r, w, DdrWrites - 1));
    static const QcomRpmhWrite want[DdrWrites] = {{0x24, 0}, {0x08, 1}, {0x34, 0x10108}, {0x38, MC0}, {0x3c, 0x2048c123}, {0x4c, 0x10108}, {0x50, ACV},
        {0x54, 0x60000003}, {0x64, 0x10108}, {0x68, SH0}, {0x6c, 0x6048c123}, {0x20, 6}, {0x2c, 7}, {0x24, 0x10000}, {0x24, 0x1010000}};
    for (unsigned i = 0; i < DdrWrites; ++i) CHECK(w[i].offset == want[i].offset && w[i].value == want[i].value);
    if (!failed) puts("ddr vote: ok");
    return failed;
}
