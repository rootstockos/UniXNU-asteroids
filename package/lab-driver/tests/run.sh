#!/bin/sh
# Host test of the lab driver switch with a throwaway key. SIGNER: the PC's lab-driver-sign.py.
set -e
here=$(cd "$(dirname "$0")" && pwd); root=$here/../../..; out=$(mktemp -d); trap 'rm -rf "$out"' EXIT; cd "$out"
export KEY=$out/key.pem SIGNER=${SIGNER:?lab-driver-sign.py}
openssl genrsa -out key.pem 3072 2>/dev/null; openssl rsa -in key.pem -pubout -out public.pem 2>/dev/null
python3 "$root/scripts/make-lab-driver-patch.py" public.pem lab.patch >/dev/null
mkdir src; (cd src; git init -q .; git apply --include='bsd/kern/lab_driver*' ../lab.patch)
${CC:-cc} -g -Wall -Wextra -Wno-deprecated-declarations -fsanitize=address,undefined -Isrc/bsd/kern -o test "$here/lab_driver_host.c" -framework Security -framework CoreFoundation
./test 2>test.log || { tail -5 test.log; exit 1; }
