#!/bin/sh
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
${CC:-cc} -std=c11 -Wall -Wextra -Werror -fsanitize=undefined,address -g -I.. -o "$out/radio" modem_radio_host.c ../ModemRadio.c ../QcomQrtr.c
"$out/radio"
