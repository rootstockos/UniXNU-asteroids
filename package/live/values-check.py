#!/usr/bin/env python3
"""Are the kernel values our tools use really in a finished kernel? A text that is only printed somewhere is not enough: each name must belong
to a node that is registered.

    values_check.py KERNEL SOURCE...      SOURCE: LiveTool.m, BenchTool.m, ... or a kernel patch; every "kern.x" in quotes and every SYSCTL_x(_kern, ...)
                                          a patch adds is looked up
    values_check.py KERNEL --names a,b    these names below kern

A node made by SYSCTL_*() is a struct sysctl_oid whose name, parent, version and handler are checked, with an entry in the start-up list. A node made
while the kernel runs has its name loaded by a function that registers nodes, itself or through one it calls. What a handler answers is not
checked (Apple's kern.sched_thread_bind_* say ENOENT without the argument enable_skstb). Ends with 1 if a name is missing."""
import array, bisect, re, struct, sys

WRITE = 0x40000000


class Kernel:
    def __init__(self, path):
        self.b = b = open(path, 'rb').read()
        self.segments, self.symbols = [], {}
        if struct.unpack_from('<I', b, 0)[0] != 0xfeedfacf:
            raise SystemExit(f'{path} is not a 64 bit Mach-O file')
        entries = []
        self.load(0, entries)
        for at in entries:
            self.load(at, [])
        self.base = min(s[0] for s in self.segments if s[2] == 0)
        self.starts = sorted(set(a for v in self.symbols.values() for a in v))

    def load(self, at, entries):
        o = at + 32
        for _ in range(struct.unpack_from('<I', self.b, at + 16)[0]):
            c, size = struct.unpack_from('<II', self.b, o)
            if c == 0x19:
                va, vs, fo, fs, _, prot = struct.unpack_from('<4QII', self.b, o + 24)
                if fs and (va, vs, fo, fs, prot) not in self.segments:
                    self.segments.append((va, vs, fo, fs, prot))
            elif c == 0x80000035:
                entries.append(struct.unpack_from('<Q', self.b, o + 16)[0])
            elif c == 2:
                so, n, to, _ = struct.unpack_from('<4I', self.b, o + 8)
                for k in range(n):
                    x, kind, _, _, value = struct.unpack_from('<IBBHQ', self.b, so + 16 * k)
                    if kind & 0xe0 == 0 and kind & 0xe == 0xe:
                        end = self.b.index(b'\0', to + x)
                        self.symbols.setdefault(self.b[to + x:end].decode('latin1'), set()).add(value)
            o += size

    def address(self, offset):
        return next((va + offset - fo for va, _, fo, fs, _ in self.segments if fo <= offset < fo + fs and va), None)

    def offset(self, address):
        return next((fo + address - va for va, _, fo, fs, _ in self.segments if va <= address < va + fs), None)

    def pointer(self, offset):                       # a chained fixup of a kernel cache: the low 30 bits count from its first byte
        return self.base + (struct.unpack_from('<Q', self.b, offset)[0] & 0x3fffffff)

    def pointers_to(self, address):
        want, at = struct.pack('<I', address - self.base), -1
        while (at := self.b.find(want, at + 1)) >= 0:
            if at % 8 == 0:
                yield at

    def texts(self, name):
        want, at = b'\0' + name.encode() + b'\0', -1
        while (at := self.b.find(want, at + 1)) >= 0:
            if (a := self.address(at + 1)) is not None:
                yield a

    def runs(self, address):
        return any(va <= address < va + vs and prot & 4 for va, vs, _, _, prot in self.segments)

    def function(self, address):
        k = bisect.bisect_right(self.starts, address)
        return self.starts[k - 1], self.starts[k] if k < len(self.starts) else address + 4

    def scan(self, targets):
        """{text address: places that load it}, {function: functions it calls}, from the code."""
        pages, loads, calls = {}, {}, {}
        for t in targets:
            pages.setdefault(t & ~0xfff, set()).add(t & 0xfff)
        registers = self.symbols.get('_sysctl_register_oid', set())
        self.registering = set()
        for va, _, fo, fs, prot in self.segments:
            if not prot & 4:
                continue
            w = array.array('I')
            w.frombytes(self.b[fo:fo + (fs & ~3)])
            for i, x in enumerate(w):
                if x & 0x9f000000 == 0x90000000:
                    imm = (x >> 5 & 0x7ffff) << 2 | x >> 29 & 3
                    imm -= (imm & 1 << 20) << 1
                    page = (va + i * 4 & ~0xfff) + (imm << 12)
                    if page in pages:
                        for y in w[i + 1:i + 12]:
                            if y & 0xffc00000 == 0x91000000 and y >> 5 & 31 == x & 31 and (y >> 10 & 0xfff) in pages[page]:
                                loads.setdefault(page + (y >> 10 & 0xfff), set()).add(va + i * 4)
                                break
                elif x & 0x7c000000 == 0x14000000:
                    imm = x & 0x3ffffff
                    imm -= (imm & 1 << 25) << 1
                    if va + i * 4 + imm * 4 in registers:
                        self.registering.add(self.function(va + i * 4)[0])
        return loads

    def calls_registering(self, start, end):
        if start in self.registering:
            return True
        for a in range(start, end, 4):
            x, = struct.unpack_from('<I', self.b, self.offset(a))
            if x & 0xfc000000 == 0x94000000:
                imm = x & 0x3ffffff
                imm -= (imm & 1 << 25) << 1
                if a + imm * 4 in self.registering:
                    return True
        return False


def static(k, name, parents):
    """The node SYSCTL_*() made: None, or what is wrong ('' if nothing)."""
    said = None
    for text in k.texts(name):
        for at in k.pointers_to(text):
            node = at - 40
            parent, kind, version = k.pointer(node), struct.unpack_from('<I', k.b, node + 20)[0], struct.unpack_from('<i', k.b, node + 72)[0]
            if parent not in parents or version != 1:
                continue
            here = k.address(node)
            if not k.runs(k.pointer(node + 48)):
                said = 'its handler is not code'
            elif not any(True for p in k.pointers_to(here)):
                said = 'nothing registers the node'
            else:
                return '', bool(kind & WRITE)
    return (said, False) if said else None


def names(path):
    text, found = open(path, errors='replace').read(), {}
    if path.endswith('.patch'):
        for m in re.finditer(r'^\+\s*SYSCTL_\w+\(_kern,\s*OID_AUTO,\s*(\w+),([^;]*)', text, re.M):
            found[m[1]] = False                      # whether it can be written is the patch's own business
    else:
        for m in re.finditer(r'"kern\.([a-z_0-9]+)"', text):
            found.setdefault(m[1], False)
        table = re.search(r'kSettable\[\] = \{(.*?)^\};', text, re.S | re.M)
        for m in re.finditer(r'^\s*\{"kern\.([a-z_0-9]+)"', table[1] if table else '', re.M):
            found[m[1]] = True
    return found


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    want = {}
    if sys.argv[2] == '--names':
        want = {n: False for n in sys.argv[3].split(',')}
    else:
        for path in sys.argv[2:]:
            some = names(path)
            if not some:
                raise SystemExit(f'{path}: no kernel value in it, so nothing would be checked')
            for n, w in some.items():
                want[n] = want.get(n, False) or w
    k = Kernel(sys.argv[1])
    parents = k.symbols.get('_sysctl__kern_children', set())
    if not parents or not k.symbols.get('_sysctl_register_oid'):
        raise SystemExit('the kernel has no symbols to check with')
    known, loads, bad = {n: static(k, n, parents) for n in want}, {}, 0
    if any(v is None for v in known.values()):
        loads = k.scan([t for n, v in known.items() if v is None for t in k.texts(n)])
    for n in sorted(want):
        if known[n]:
            said, writes = known[n]
            said = said or ('cannot be set' if want[n] and not writes else '')
            how = 'in the start-up list'
        else:
            where = {k.function(a) for t in k.texts(n) for a in loads.get(t, ())}
            said = '' if any(k.calls_registering(*f) for f in where) else 'loaded, but not where nodes are registered' if where else 'NO NODE'
            how = 'registered while it runs'
        bad += bool(said)
        print(f"kern.{n}: {'MISSING: ' + said if said else 'ok, ' + how}{', to be set by live sysctl' if want[n] else ''}")
    print(f'{len(want) - bad} of {len(want)} values are in the kernel')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
