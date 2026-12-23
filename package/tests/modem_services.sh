#!/bin/sh
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
sed -n '/^bool wifiHasTheCarveout() {/,/^}/p' ../ModemProbe.cpp > "$out/carveout.inc"
f="-Wall -Wextra -Werror -fsanitize=undefined,address -g"
${CC:-cc} -std=c11 $f -c -o "$out/services.o" ../ModemServices.c
${CC:-cc} -std=c11 $f -c -o "$out/qrtr.o" ../QcomQrtr.c
${CXX:-c++} -std=c++17 $f -I"$out" -I.. -o "$out/modem" modem_services_host.cpp "$out/services.o" "$out/qrtr.o"
"$out/modem"
