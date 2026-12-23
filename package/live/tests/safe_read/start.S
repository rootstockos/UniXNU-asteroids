.globl _start
_start: ldr x0,=0x40100000
 mov sp,x0
 mrs x1,CurrentEL
 adrp x0,vecs
 add x0,x0,:lo12:vecs
 msr vbar_el1,x0
 isb
 bl main
1: wfi
 b 1b
.p2align 11
vecs: .rept 16
 b unexpected
 .p2align 7
.endr
unexpected: mrs x0,esr_el1
 mrs x1,elr_el1
 bl bad
2: wfi
 b 2b
