#!/bin/sh
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
${CC:-cc} -std=c11 -Wall -Wextra -Werror -fsanitize=undefined,address -O1 -g -I.. -o "$out/icp" icp_host.c ../IcpWire.c ../IcpPicture.c
"$out/icp"
