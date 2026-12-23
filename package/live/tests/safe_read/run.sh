#!/bin/sh
# SafeRead.c at EL1 in an emulator: normal memory, a device register, and an address nobody answers. Needs clang, ld.lld and qemu.
set -e
cd "$(dirname "$0")"
command -v qemu-system-aarch64 >/dev/null && command -v ld.lld >/dev/null || { echo "safe read: skipped (no qemu-system-aarch64 or ld.lld)"; exit 0; }
out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
cc="${CLANG:-clang} --target=aarch64-none-elf -O2 -ffreestanding -mgeneral-regs-only -Wall -Wextra"
$cc -c ${SAFE_READ:-../../../SafeRead.c} -o "$out/sr.o"; $cc -c test.c -o "$out/test.o"; $cc -c start.S -o "$out/start.o"
ld.lld -Ttext=0x40080000 -e _start "$out/start.o" "$out/test.o" "$out/sr.o" -o "$out/t.elf"
timeout 20 qemu-system-aarch64 -M virt -cpu cortex-a76 -m 64 -nographic -monitor none -serial stdio -kernel "$out/t.elf" > "$out/said"
cat "$out/said"
grep -q '^safe read: ok$' "$out/said" && grep -q '^control, a plain load: UNEXPECTED EXCEPTION' "$out/said"
