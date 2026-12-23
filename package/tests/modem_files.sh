#!/bin/sh
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
${CC:-cc} -std=c11 -Wall -Wextra -Werror -fsanitize=undefined,address -g -I.. -o "$out/files" modem_files_host.c ../ModemFiles.c
"$out/files"
