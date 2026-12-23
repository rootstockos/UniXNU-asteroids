#!/usr/bin/env python3
"""Make the kernel patch that lets the holder of the lab key try a GPU driver on the running phone. Lab images only.

    make-lab-driver-patch.py PUBLIC.pem OUTPUT.patch

Build the kernel with UNIXNU_EXTRA_PATCHES=OUTPUT.patch. Without that the kernel has neither the key nor the sysctl:
check-no-lab-driver.py proves it for a finished kernel. The private half never comes near the build. package/lab-driver/lab_driver.inc
is the code and says what the kernel checks. XNU's source tree is not needed: the hunks below carry their context."""
import base64
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
OID = bytes.fromhex('300d06092a864886f70d0101010500')   # rsaEncryption


def modulus(pem):
    body = re.fullmatch(r'\s*-----BEGIN PUBLIC KEY-----([A-Za-z0-9+/=\s]+)-----END PUBLIC KEY-----\s*', pem)
    if not body:
        raise SystemExit('need one PEM public key, and nothing else')
    data = base64.b64decode(''.join(body[1].split()), validate=True)

    def element(at, tag):
        if data[at] != tag:
            raise SystemExit('not an RSA public key')
        length, at = data[at + 1], at + 2
        if length & 0x80:
            count = length & 0x7f
            length, at = int.from_bytes(data[at:at + count], 'big'), at + count
        return at, at + length
    at, end = element(0, 0x30)
    if end != len(data) or data[at:at + len(OID)] != OID:
        raise SystemExit('not an RSA public key')
    at, _ = element(at + len(OID), 0x03)
    at, _ = element(at + 1, 0x30)
    at, end = element(at, 0x02)
    number = data[at:end].lstrip(b'\0')
    at, end2 = element(end, 0x02)
    if len(number) != 384 or not number[0] & 0x80 or data[at:end2] != b'\x01\0\x01':
        raise SystemExit('the lab key must be RSA-3072 with the exponent 65537')
    return number


def new_file(path, text):
    lines = text.splitlines()
    return f'diff --git a/{path} b/{path}\nnew file mode 100644\n--- /dev/null\n+++ b/{path}\n@@ -0,0 +1,{len(lines)} @@\n' + ''.join(
        f'+{line}\n' for line in lines)


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    if os.environ.get('CI') or os.environ.get('GITHUB_ACTIONS'):
        raise SystemExit('the lab driver switch is for lab images built by hand, not for CI')
    number = modulus(Path(sys.argv[1]).read_text())
    rows = [', '.join(f'0x{byte:02x}' for byte in number[i:i + 16]) for i in range(0, len(number), 16)]
    key = '/* The public half of the lab key (make-lab-driver-patch.py). */\nstatic const uint8_t lab_driver_modulus[] = {\n' + ''.join(
        f'\t{row},\n' for row in rows) + '};\n'
    Path(sys.argv[2]).write_text(new_file('bsd/kern/lab_driver_key.inc', key) + new_file(
        'bsd/kern/lab_driver.inc', (ROOT / 'package/lab-driver/lab_driver.inc').read_text()) +
        (ROOT / 'package/lab-driver/hooks.patch').read_text())
    print(f'{sys.argv[2]}: lab driver patch')


if __name__ == '__main__':
    main()
