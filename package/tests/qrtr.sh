#!/bin/sh
# Host test of the router's confirmations (../QcomQrtr.c), and that it finds planted mistakes.
set -e
cd "$(dirname "$0")"; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT
build() {   # NAME: tests/qrtr_host.c with $out/NAME/QcomQrtr.c
    cp ../QcomQrtr.h "$out/$1"; cp qrtr_host.c "$out/$1/tests"
    ${CC:-cc} -std=c11 -Wall -Wextra -Werror -Wno-unused-variable -fsanitize=undefined,address -fno-sanitize-recover=undefined -o "$out/$1/host" "$out/$1/tests/qrtr_host.c" "$out/$1/QcomQrtr.c"
}
mkdir -p "$out/good/tests"; cp ../QcomQrtr.c "$out/good"; build good; "$out/good/host"
plant() {   # NAME SED
    mkdir -p "$out/$1/tests"; sed "$2" ../QcomQrtr.c > "$out/$1/QcomQrtr.c"
    if cmp -s ../QcomQrtr.c "$out/$1/QcomQrtr.c"; then echo "$1: nothing planted"; exit 1; fi
    build "$1"
    if "$out/$1/host" > /dev/null 2>&1; then echo "$1: not found"; exit 1; fi
}
plant sender-named 's/put32(pkt + 4, dst_node); put32(pkt + 8, dst_port);/put32(pkt + 4, src_node); put32(pkt + 8, src_port);/'
plant from-control 's/emit(q, QCOM_QRTR_RESUME_TX, dst_port,/emit(q, QCOM_QRTR_RESUME_TX, QCOM_QRTR_PORT_CTRL,/'
plant to-control 's/dst_port, src_node, src_port, pkt/dst_port, src_node, QCOM_QRTR_PORT_CTRL, pkt/'
plant to-hello-node 's/dst_port, src_node, src_port, pkt/dst_port, q->remote_node, src_port, pkt/'
plant never 's/^        if (confirm) {/        if (0) {/'
plant always 's/^        if (confirm) {/        if (1) {/'
plant counted-anyway 's/if (!emit(q, QCOM_QRTR_RESUME_TX, dst_port, src_node, src_port, pkt, sizeof pkt)) q->resumes_sent++;/(void)emit(q, QCOM_QRTR_RESUME_TX, dst_port, src_node, src_port, pkt, sizeof pkt); q->resumes_sent++;/'
echo "router: 7 planted mistakes found"
