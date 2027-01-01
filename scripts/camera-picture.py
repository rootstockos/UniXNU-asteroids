#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""An image of the small picture in the log's "[camera] picture" rows (package/CameraHw.c): camera-picture.py LOG OUT.png

Later rows replace earlier ones. Each character is the square root of four times a 10-bit value, from '0'; three make a pixel."""
import re
import struct
import sys
import zlib

SCALE = 12


def main(log, out):
    rows = {}
    for line in open(log, errors='replace'):
        found = re.search(r'\[camera\] picture (\d\d) ([0-o]{120})', line)
        if found:
            rows[int(found[1])] = [(ord(c) - 48) ** 2 / 4 for c in found[2]]
    if len(rows) != 30:
        sys.exit(f'{len(rows)} of 30 rows of a picture in {log}')
    # Black is 64; the grey world gives red and blue their weight; the brightest hundredth is white.
    rows = [[max(v - 64, 0) for v in rows[y]] for y in range(30)]
    mean = [sum(sum(r[c::3]) for r in rows) / 1200 or 1 for c in range(3)]
    gain = [min(mean[1] / m, 4) for m in mean]
    white = sorted(v * gain[i % 3] for r in rows for i, v in enumerate(r))[-36] or 1
    lines = b''
    for r in rows:
        shown = [round(255 * min(v * gain[i % 3] / white, 1) ** (1 / 2.2)) for i, v in enumerate(r)]
        lines += (b'\0' + b''.join(bytes(shown[x * 3:x * 3 + 3]) * SCALE for x in range(40))) * SCALE

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data))
    with open(out, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', 40 * SCALE, 30 * SCALE, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(lines)) + chunk(b'IEND', b''))
    print(out)


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(*sys.argv[1:])
