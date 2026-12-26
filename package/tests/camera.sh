#!/bin/sh
# UNIXNU: the UniXNU checkout, for kits/ArmSmmu4K (default: beside this repository)
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
smmu=${UNIXNU:-../../../UniXNU}/kits/ArmSmmu4K
[ -f "$smmu/ArmSmmu4K.c" ] || { echo "camera: no $smmu (set UNIXNU)"; exit 1; }
f="-Wall -Wextra -Werror -fsanitize=undefined,address -g -O2"
for s in "$smmu/ArmSmmu4K.c" "$smmu/ArmSmmu4KContext.c" "$smmu/ArmSmmu4KProgram.c" ../Sm8550AppsSmmu.c ../CameraHw.c ../QcomCamCci.c; do
    ${CC:-cc} -std=c11 $f -include kernel_checks.h -I. -I.. -c -o "$out/$(basename "$s" .c).o" "$s"
done
${CXX:-c++} -std=c++17 $f -I. -I.. -I"$smmu" -o "$out/camera" camera_host.cpp ../CameraProbe.cpp "$out"/*.o
"$out/camera" "$out/rows"
python3 ../../scripts/camera-picture.py "$out/rows" "$out/picture.png" > /dev/null
[ -s "$out/picture.png" ] || { echo "camera: no picture"; exit 1; }
[ -z "$KEEP" ] || cp "$out/picture.png" "$out/rows" "$KEEP/"
