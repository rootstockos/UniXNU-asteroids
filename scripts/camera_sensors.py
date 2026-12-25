#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The settings of the main, the tele and the front camera's sensors, for the kernel (package/CameraHw.c).

  camera_sensors.py --take VENDOR   once: copy the phone's sensor modules (VENDOR/lib64/camera/) into .cache/camera-sensors/
  camera_sensors.py OUTPUT          make sensors.bin of them; scripts/build-camera-plugin.py does that for the add-on

The modules belong to the phone's maker: they and what is made of them stay on the computer that builds and are in no repository.

A module is a container of numbered pieces. What is used of it: the sensor's ID, the registers to set after power-up, the modes (the size, the
timing and more registers) and the registers that start the pictures. sensors.bin is 16-bit words: for each sensor its ID, the number of words
that follow (low, high), and the words: kind << 12 | n, as `enum camera_setting` in package/CameraHw.h."""
import shutil
import struct
import sys
from pathlib import Path

CACHE = Path(__file__).resolve().parents[1] / '.cache/camera-sensors'
# As in modules[] of package/CameraHw.c: the ID, then the mode: width, height, pixel clocks a line, lines a frame, three-wire lanes, lanes, settle.
SENSORS = {
    's5kjn5_tele': (0x38e5, 4096, 3072, 6320, 4844, True, 3, 23),
    's5kgn9_main': (0x08e9, 4080, 3072, 5280, 6528, True, 3, 26),
    's5kkd1_front': (0x4841, 3280, 2464, 3648, 5142, False, 4, 20),
}
NAME = 'com.qti.sensormodule.arcanine_shinetech_%s.bin'
WORDS, BYTES, PAUSE, START = 0, 1, 2, 15
MODE, REGISTER, PAGE = 300, 56, 0xfcfc


class Module:
    def __init__(self, data):
        self.data = data
        assert data.startswith(b'QTI Chromatix Header'), 'another kind of file'
        parts = {t: (at, size) for t, at, size in struct.iter_unpack('<3I', data[0xb4:0xb4 + 36])}
        at, size = parts[3]
        self.base = parts[1][0]
        self.pieces = {i: (o, n, kind) for i, o, n, kind in struct.iter_unpack('<4I', data[at:at + size // 16 * 16])}

    def piece(self, number):
        at, size, _ = self.pieces[number]
        return self.data[self.base + at:self.base + at + size]

    def words(self, number):
        b = self.piece(number)
        return struct.unpack(f'<{len(b) // 4}I', b)

    def settings(self, count, number):
        """The kernel's words for one list of registers; neighbours are put together."""
        b, out, run = self.piece(number), [], None
        assert len(b) == count * REGISTER, 'a list of another length'
        for u in struct.iter_unpack('<14I', b):
            at, n, values, wide, does, waits, delay = u[6], u[7], u[8], u[10], u[11], u[12], u[13]
            if does == 4:                       # wait for a value: only when the pictures stop
                continue
            v = self.words(values)
            assert does in (0, 1) and wide in (1, 2) and u[9] == 2 and len(v) == n and at < 65536 and max(v) < 1 << 8 * wide, 'a write of another kind'
            if run and run[0] == wide and run[1] + len(run[2]) * wide == at and at != PAGE and run[1] != PAGE and wide == 2 and len(run[2]) + n < 4096:
                run[2].extend(v)
            else:
                run = [wide, at, list(v)]
                out.append(run)
            if waits:
                us = self.words(delay)[0]
                assert us < 400000, 'a long pause'
                if us:
                    out.append((us + 99) // 100)
                    run = None
        words = []
        for r in out:
            words += [PAUSE << 12 | r] if isinstance(r, int) else [(WORDS if r[0] == 2 else BYTES) << 12 | len(r[2]), r[1], *r[2]]
        return words

    def sensor(self, identity, *wanted):
        top = struct.unpack_from('<174I', self.data, self.base)
        assert top[17] == identity, f'sensor {top[17]:04x} and not {identity:04x}'
        lists = self.words(top[133])
        assert top[132] == 1 and len(lists) == 3, 'more than one list after power-up'
        for number, (_, size, kind) in self.pieces.items():
            if kind != 0x20:
                continue
            for at in range(0, size, MODE):
                mode = struct.unpack('<75I', self.piece(number)[at:at + MODE])
                streams = self.words(mode[8])
                size_of = [streams[19 * i + 5:19 * i + 7] for i in range(mode[7]) if streams[19 * i + 2] == 0x2b]
                if (*(size_of or [(0, 0)])[0], mode[11], mode[12], bool(mode[26]), mode[22], mode[25]) == wanted:
                    set_up = self.settings(lists[1], lists[2]) + self.settings(mode[29], mode[30])
                    start = self.settings(top[116], top[117])
                    return set_up + [WORDS << 12 | 1, PAGE, 0x4000, START << 12] + start
        raise AssertionError(f'no mode {wanted}')


def build(source=CACHE):
    """sensors.bin, or None without the modules."""
    if not all((source / (NAME % n)).is_file() for n in SENSORS):
        return None
    out = []
    for name, (identity, *mode) in SENSORS.items():
        words = Module((source / (NAME % name)).read_bytes()).sensor(identity, *mode)
        out += [identity, len(words) & 0xffff, len(words) >> 16, *words]
    return struct.pack(f'<{len(out)}H', *out)


def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--take':
        CACHE.mkdir(parents=True, exist_ok=True)
        for name in SENSORS:
            shutil.copyfile(Path(sys.argv[2]) / 'lib64/camera' / (NAME % name), CACHE / (NAME % name))
        return print(f'{len(SENSORS)} files in {CACHE}')
    if len(sys.argv) != 2 or sys.argv[1].startswith('-'):
        sys.exit(__doc__)
    data = build()
    if data is None:
        sys.exit(f'{CACHE} is empty: camera_sensors.py --take VENDOR')
    Path(sys.argv[1]).write_bytes(data)
    print(f'{len(data)} bytes')


if __name__ == '__main__':
    main()
