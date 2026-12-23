// SPDX-License-Identifier: BSD-2-Clause-Patent
// asteroids: one 32-bit load from a device register that may refuse it. XNU turns an external abort into a panic before any of its recovery
// tables is asked (osfmk/arm64/sleh.c: arm64_platform_error), so for the length of the load this CPU's exception vectors point at the table
// below, with interrupts and debug exceptions off: an abort (synchronous, or an SError before the barriers end) skips the load and is reported.
// Nothing here uses the stack or memory while the table is in place. live/tests/safe_read runs this file in an emulator at EL1.
// It does not help when the bus never answers, or when the hypervisor ends the machine instead of passing the abort on.
#include <stdint.h>
int asteroids_safe_read32(const volatile uint32_t *at, uint32_t *value);
__asm__(
#ifdef __APPLE__
#define SR_SYMBOL "_asteroids_safe_read32_asm"
#define SR_VECTORS "_asteroids_safe_read_vectors"
#define SR_PAGE(s) s "@PAGE"
#define SR_OFF(s) s "@PAGEOFF"
#else
#define SR_SYMBOL "asteroids_safe_read32_asm"
#define SR_VECTORS "asteroids_safe_read_vectors"
#define SR_PAGE(s) s
#define SR_OFF(s) ":lo12:" s
#endif
	".text\n"
	// x9..x12 belong to the load below; x12 becomes 1 when it was refused. An SError comes after the load: only the barrier is resumed.
	".macro SR_SYNC\n"
	"  mov x12, #1\n"
	"  mrs x13, elr_el1\n"
	"  add x13, x13, #4\n"
	"  msr elr_el1, x13\n"
	"  eret\n"
	".endm\n"
	".macro SR_SERROR\n"
	"  mov x12, #1\n"
	"  eret\n"
	".endm\n"
	".macro SR_NONE\n"          // masked: cannot happen
	"  b .\n"
	".endm\n"
	".p2align 11\n"
	SR_VECTORS ":\n"
	"  SR_SYNC\n  .p2align 7\n  SR_NONE\n  .p2align 7\n  SR_NONE\n  .p2align 7\n  SR_SERROR\n  .p2align 7\n"      // on SP_EL0
	"  SR_SYNC\n  .p2align 7\n  SR_NONE\n  .p2align 7\n  SR_NONE\n  .p2align 7\n  SR_SERROR\n  .p2align 7\n"      // on SP_EL1
	".globl " SR_SYMBOL "\n"
	".p2align 2\n"
	SR_SYMBOL ":\n"             // x0 = address; returns the value, or bit 32 set
	"  adrp x10, " SR_PAGE(SR_VECTORS) "\n"
	"  add x10, x10, " SR_OFF(SR_VECTORS) "\n"
	"  mrs x9, daif\n"
	"  msr daifset, #0xb\n"     // debug, IRQ, FIQ
	"  msr daifclr, #0x4\n"     // an SError that is older than this belongs to XNU
	"  dsb sy\n"
	"  isb\n"
	"  mov x12, #0\n"
	"  mov w8, #0\n"
	"  mrs x11, vbar_el1\n"
	"  msr vbar_el1, x10\n"
	"  isb\n"
	"  ldr w8, [x0]\n"
	"  dsb sy\n"
	"  isb\n"
	"  msr vbar_el1, x11\n"
	"  isb\n"
	"  msr daif, x9\n"
	"  orr x0, x8, x12, lsl #32\n"
	"  ret\n"
);
extern uint64_t asteroids_safe_read32_asm(const volatile uint32_t *at);
int asteroids_safe_read32(const volatile uint32_t *at, uint32_t *value) {
	const uint64_t r = asteroids_safe_read32_asm(at);
	*value = (uint32_t)r;
	return (int)(r >> 32);      // 0: read
}
