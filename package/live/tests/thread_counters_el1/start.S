// A bare machine for el1.c: at EL2 (if QEMU starts there) a stand-in hypervisor that refuses counter registers, at EL1 the test, at EL0 a loop.
.section .text.start
.globl _start
_start:
    mrs x0, CurrentEL
    lsr x0, x0, #2
    cmp x0, #2
    b.ne 1f
    ldr x1, =el2_vectors
    msr VBAR_EL2, x1
    mov x1, #(1 << 31)              // EL1 is AArch64
    msr HCR_EL2, x1
    mrs x1, PMCR_EL0                // all counters for EL1
    ubfx x1, x1, #11, #5
    msr MDCR_EL2, x1
    ldr x1, =stack_el2
    mov sp, x1
    mov x1, #0x3c5
    msr SPSR_EL2, x1
    adr x1, 1f
    msr ELR_EL2, x1
    eret
1:  ldr x1, =el1_vectors
    msr VBAR_EL1, x1
    ldr x1, =stack_el1
    mov sp, x1
    mov x1, #(3 << 20)
    msr CPACR_EL1, x1
    isb
    mrs x0, CurrentEL
    mrs x0, ID_AA64MMFR0_EL1
    bl main
    // semihosting: exit with main's value
finish:
    ldr x1, =exit_block
    str x0, [x1, #8]
    mov x0, #0x20
    hlt #0xf000
    b finish

.macro slot target
    .p2align 7
    b \target
.endm
.p2align 11
el1_vectors:
    .rept 4
    slot el1_bad
    .endr
    slot el1_sync
    slot el1_bad
    slot el1_bad
    slot el1_bad
    slot el0_sync
    .rept 7
    slot el1_bad
    .endr
// The same registers a kernel keeps: all of them, and the pc from ELR_EL1.
el1_sync:
    sub sp, sp, #272
    stp x0, x1, [sp]
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x29, x30, [sp, #160]
    mrs x0, ELR_EL1
    str x0, [sp, #176]
    mov x0, sp
    mrs x1, ESR_EL1
    bl el1_trap
    ldr x0, [sp, #176]
    msr ELR_EL1, x0
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x29, x30, [sp, #160]
    add sp, sp, #272
    eret
el1_bad:
    mrs x0, ESR_EL1
    mrs x1, ELR_EL1
    b unexpected
el0_sync:                           // the loop's svc: back to run_app's caller
    ldp x29, x30, [sp], #16
    ret
.globl run_app
run_app:                            // x0: turns of a loop of two instructions at EL0
    stp x29, x30, [sp, #-16]!
    mov x1, #0x3c0
    msr SPSR_EL1, x1
    adr x1, 2f
    msr ELR_EL1, x1
    isb
    eret
2:  subs x0, x0, #1
    b.ne 2b
    svc #0
.globl hyp
hyp:                                // x0: what (el1.c), x1: value
    hvc #0
    ret

.p2align 11
el2_vectors:
    .rept 8
    slot el2_bad
    .endr
    slot el2_sync
    .rept 7
    slot el2_bad
    .endr
el2_sync:
    stp x2, x3, [sp, #-16]!
    mrs x2, ESR_EL2
    lsr x3, x2, #26
    cmp x3, #0x16                   // hvc
    b.eq el2_order
    cmp x3, #0x18                   // a register it does not give
    b.ne el2_bad
    ldr x2, =refusals
    ldr x3, [x2]
    add x3, x3, #1
    str x3, [x2]
    ldr x2, =answer
    ldr x2, [x2]
    cbz x2, el2_zero
    msr ESR_EL1, x2                 // refused: an exception for EL1, as a hypervisor passes it on
    mrs x2, ELR_EL2
    msr ELR_EL1, x2
    mrs x2, SPSR_EL2
    msr SPSR_EL1, x2
    mrs x2, VBAR_EL1
    add x2, x2, #0x200
    msr ELR_EL2, x2
    mov x2, #0x3c5
    msr SPSR_EL2, x2
    ldp x2, x3, [sp], #16
    eret
el2_zero:                           // or: reads give 0, writes do nothing. All reads in question go to x2..x7.
    mrs x2, ELR_EL2
    add x2, x2, #4
    msr ELR_EL2, x2
    mrs x2, ESR_EL2
    tbz x2, #0, 3f
    ubfx x2, x2, #5, #5
    cmp x2, #2
    b.eq 4f
    cmp x2, #3
    b.eq 5f
    cmp x2, #4
    csel x4, xzr, x4, eq
    cmp x2, #5
    csel x5, xzr, x5, eq
    cmp x2, #6
    csel x6, xzr, x6, eq
    cmp x2, #7
    csel x7, xzr, x7, eq
3:  ldp x2, x3, [sp], #16
    eret
4:  str xzr, [sp]
    b 3b
5:  str xzr, [sp, #8]
    b 3b
el2_order:
    cmp x0, #0
    b.eq 6f
    cmp x0, #1
    b.eq 7f
    msr S3_4_C3_C1_5, x1            // HDFGWTR_EL2: single registers, writes
    b 3b
6:  msr MDCR_EL2, x1
    b 3b
7:  msr S3_4_C3_C1_4, x1            // HDFGRTR_EL2: reads
    b 3b
el2_bad:
    mrs x0, ESR_EL2
    mrs x1, ELR_EL2
    b unexpected

.data
.p2align 4
exit_block: .quad 0x20026, 0        // ADP_Stopped_ApplicationExit
.globl refusals
refusals: .quad 0
.globl answer
answer: .quad 0
.bss
.p2align 4
.skip 65536
stack_el1:
.skip 4096
stack_el2:
