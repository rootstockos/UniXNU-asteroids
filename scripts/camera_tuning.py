#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What the phone's maker measured of the cameras' colours, for the plug-in (hal/CameraTint.h).

  camera_tuning.py   show it; scripts/build-camera-plugin.py puts it into streams.plist

It is read from the tuning files under "Cameras" in proprietary-files.txt, which scripts/extract-files.py puts into .cache/firmware/. As with the
sensors' settings (camera_sensors.py), they and what is made of them stay on the computer that builds.

A tuning file is a container as the sensor modules are, with a table of names before the pieces: 60 bytes an entry, the name at 4 and the place and
the size of its structure at 48 and 52. What is used: refPtV1, how red and how blue each sensor sees white (as parts of green) in ten kinds of
light, from the shade to a candle, in the same order for all of them."""
import struct
from pathlib import Path

CACHE = Path(__file__).resolve().parents[1] / '.cache/firmware'
# By the camera's number, package/CameraHw.h.
TUNED = {0: 'imx355_uw', 1: 'back_s5kjn5', 2: 's5kgn9_wide', 3: 's5kkd1_front'}
NAME = 'com.qti.tuned.arcanine_%s.bin'
LIGHTS = 10


def structure(data, wanted):
    assert data.startswith(b'QTI Chromatix Header'), 'another kind of file'
    at, size = struct.unpack_from('<2I', data, 0xac)
    base = next(a for kind, a, _ in struct.iter_unpack('<3I', data[0xb4:0xb4 + 36]) if kind == 1)
    for entry in range(at, at + size - 59, 60):
        if data[entry + 4:entry + 36].split(b'\0')[0].decode('latin1') == wanted:
            place, length = struct.unpack_from('<2I', data, entry + 48)
            return data[base + place:base + place + length]
    raise AssertionError(f'no {wanted}')


def white(data):
    points = struct.unpack_from(f'<{2 * LIGHTS}f', structure(data, 'refPtV1'), 24)
    assert all(.1 < p < 2.5 for p in points), 'no white points'
    return [round(p, 5) for p in points]


def build(source=CACHE):
    """{'0': [red, blue, red, blue, ...], ...} for the four cameras, or None without the files."""
    files = {n: source / (NAME % name) for n, name in TUNED.items()}
    if not all(f.is_file() for f in files.values()):
        return None
    return {str(n): white(f.read_bytes()) for n, f in files.items()}


def main():
    found = build()
    if not found:
        raise SystemExit(f'{CACHE} lacks the tuning files: scripts/extract-files.py --section Cameras')
    for n, name in TUNED.items():
        points = found[str(n)]
        print(f'{n} {name:14}', '  '.join(f'{r:.3f} {b:.3f}' for r, b in zip(points[::2], points[1::2])))


if __name__ == '__main__':
    main()
