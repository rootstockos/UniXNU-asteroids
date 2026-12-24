#!/bin/sh
# UNIXNU: the UniXNU checkout, for kits/ArmSmmu4K (default: beside this repository)
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
smmu=${UNIXNU:-../../../UniXNU}/kits/ArmSmmu4K; bridge=../../drivers/QcomSdx70Baseband
[ -f "$smmu/ArmSmmu4K.c" ] || { echo "modem ipa: no $smmu (set UNIXNU)"; exit 1; }
f="-Wall -Wextra -Werror -fsanitize=undefined,address -g -O1"
for s in "$smmu/ArmSmmu4K.c" "$smmu/ArmSmmu4KContext.c" "$smmu/ArmSmmu4KProgram.c" ../Sm8550AppsSmmu.c; do
    ${CC:-cc} -std=c11 $f -c -o "$out/$(basename "$s" .c).o" "$s"
done
${CXX:-c++} -std=c++17 $f -I. -I.. -I"$smmu" -isystem "$bridge/ipa" -isystem "$bridge/commcenter" -isystem "$bridge/include" -isystem "$bridge/transport" -isystem "$bridge/ims" \
    -o "$out/ipa" modem_ipa_host.cpp ../ModemIpa.cpp "$out"/*.o
"$out/ipa"
