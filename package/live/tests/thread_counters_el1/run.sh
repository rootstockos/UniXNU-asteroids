#!/bin/bash
# The register code and the guard at EL1, in QEMU. Needs clang, ld.lld and qemu-system-aarch64 (8 or newer); a few seconds.
set -euo pipefail
cd "$(dirname "$0")"; package=$(cd ../../.. && pwd); out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
sed -n '/^+uintptr_t lab_msr_range/,/^+#endif/p' "$package/thread-counters.patch" | sed 's/^+//' > "$out/guard.inc"
grep -q 'set_saved_state_pc' "$out/guard.inc"
flags=(--target=aarch64-none-elf -march=armv8.6-a -mgeneral-regs-only -ffreestanding -fno-stack-protector -mno-outline-atomics -mstrict-align -O1 -Wall -Wextra -Wno-unused-function -Werror "-I$out")
names=(); for n in setup stop read first last refused; do names+=("-Dlab_counts_$n=_lab_counts_$n"); done      # the assembly has Mach-O names
clang "${flags[@]}" "${names[@]}" -DCOUNTS_EL1_TEST -c -o "$out/counters.o" "$package/ThreadCounters.c"
clang "${flags[@]}" -c -o "$out/start.o" start.S
once() {   # NAME MACHINE CPU [DEFINE]
  clang "${flags[@]}" "${names[@]}" ${4:+"$4"} -c -o "$out/$1.o" el1.c
  ld.lld -Ttext=0x40080000 -e _start -o "$out/$1" "$out/start.o" "$out/$1.o" "$out/counters.o"
  timeout 40 qemu-system-aarch64 -M "$2" -cpu "$3" -m 128 -nographic -monitor none -serial stdio -icount shift=0 -semihosting-config enable=on,target=native -kernel "$out/$1"
}
once plain virt max
once older virt cortex-a710
once absent virt max,pmu=off -DNO_PMU
once hypervisor virt,virtualization=on max -DHYP
echo "thread counters at EL1: ok"
