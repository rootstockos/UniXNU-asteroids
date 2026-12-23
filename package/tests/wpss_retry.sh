#!/bin/sh
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
sed -n '/^bool startAgain() {/,/^}/p' ../WpssProbe.cpp > "$out/again.inc"
${CXX:-c++} -std=c++17 -Wall -Wextra -Werror -fsanitize=undefined,address -I"$out" -o "$out/wpss_retry" wpss_retry_host.cpp
"$out/wpss_retry"
