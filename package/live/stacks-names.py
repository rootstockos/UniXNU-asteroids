#!/usr/bin/env python3
"""Put names to `live stacks`: what the threads of a process waited for (needs a Mac with ipsw, and the dyld cache of the phone's iOS).

    stacks-names.py STACKS --cache dyld_shared_cache_arm64e [--dylib NAME=FILE]... [--bench rows.jsonl] [--thread TEXT] [--min MS] [--depth N]

"runnable" is the time a thread was running or waiting for a core; "on a core" is what the kernel counted for it (older recordings lack it).
The difference is the wait for a core, plus the moments the recorder itself stops the thread.

Without --bench: every thread, its longest stays in one place and where it was most. With --bench: for each gesture, the frame gaps over
--min ms (default 60) with what every thread did in them that was not in its usual wait all the time.
"""
import argparse, bisect, collections, json, re, subprocess
from pathlib import Path

STATE = {1: 'running', 2: 'stopped', 3: 'waiting', 4: 'uninterruptible', 5: 'halted'}


class Names:
    def __init__(self, cache, base, images, dylibs):
        self.cache, self.slide, self.tables = Path(cache), base - 0x180000000, {}
        self.work = self.cache.parent / 'named'
        self.work.mkdir(exist_ok=True)
        listing = self.work / 'dylibs.json'
        if not listing.is_file():
            listing.write_text(subprocess.check_output(['ipsw', 'dyld', 'info', '-l', '-j', self.cache], text=True, stderr=subprocess.DEVNULL))
        found = json.loads(listing.read_text())
        found = found.get('dylibs', found) if isinstance(found, dict) else found
        self.cached = sorted((int(str(d.get('load_address', d.get('address', 0))), 0), d['name']) for d in found)
        self.outside = sorted((base, path) for base, path in images)
        self.dylibs = dylibs
        self.seen = {}
        self.files = {}

    def symbols(self, path, file):
        if file not in self.tables:
            rows = []
            for line in subprocess.run(['nm', '-n', file], capture_output=True, text=True).stdout.splitlines():
                part = line.split(' ', 2)
                if len(part) == 3 and part[0] and part[1] in 'tTsS':
                    rows.append((int(part[0], 16), part[2]))
            names = subprocess.run(['c++filt'], input='\n'.join(n for _, n in rows), capture_output=True, text=True).stdout.split('\n') if rows else []
            self.tables[file] = ([a for a, _ in rows], names)
        return self.tables[file]

    def lookup(self, at):
        if at in self.seen:
            return self.seen[at]
        self.seen[at] = text = self.find(at)
        return text

    def find(self, at):
        plain = at - self.slide
        k = bisect.bisect_right(self.cached, (plain, '\uffff')) - 1
        inside = k >= 0 and 0x180000000 <= plain < self.cached[-1][0] + (64 << 20)
        if inside:
            path = self.cached[k][1]
            if path not in self.files:
                file = self.work / path.lstrip('/')
                made = [file] if file.is_file() else [p for p in self.work.rglob(Path(path).name) if p.is_file()]
                if not made:
                    subprocess.run(['ipsw', 'dyld', 'extract', self.cache, path, '-o', self.work, '--force'], capture_output=True)
                    made = [p for p in self.work.rglob(Path(path).name) if p.is_file()]
                self.files[path] = made[0] if made else file      # one try per library
            file = self.files[path]
            where = plain
        else:
            k = bisect.bisect_right(self.outside, (at, '\uffff')) - 1
            if k < 0:
                return hex(at)
            base, path = self.outside[k]
            file, where = self.dylibs.get(Path(path).name), at - base
            if not file:
                return f'{Path(path).name}+{where:#x}'
        starts, names = self.symbols(path, str(file))
        k = bisect.bisect_right(starts, where) - 1
        if k < 0:
            return f'{Path(path).name}+{where:#x}'
        return f'{re.sub(r"[(].*", "", names[k]) if not names[k].startswith(("-[", "+[")) else names[k]} ({Path(path).name})'


def read(path):
    d = dict(threads={}, spans=collections.defaultdict(list), stacks={}, images=[], cache=0, cpu=collections.defaultdict(list), task=[], run=[])
    for line in open(path):
        w = line.split()
        if not w:
            continue
        if w[0] == 'cache':
            d['cache'] = int(w[1], 16)
        elif w[0] == 'image':
            d['images'].append((int(w[1], 16), line.split(' ', 2)[2].strip()))
        elif w[0] == 'thread':
            d['threads'][int(w[1])] = (int(w[2]), ' '.join(w[3:]))
        elif w[0] == 'at':
            d['spans'][int(w[1])].append((int(w[3]), int(w[4]), int(w[2]), int(w[5])))
        elif w[0] == 'cpu':                                 # time, then CPU time so far in us: user, kernel (big cores), then little cores or nothing
            d['cpu'][int(w[1])].append([int(x) for x in w[2:]])
        elif w[0] == 'task':                                # time, then so far: faults, page-ins, copies, Mach and Unix calls, switches
            d['task'].append([int(x) for x in w[1:]])
        elif w[0] == 'run':                                 # time, then so far in us, all threads: runnable, on a core
            d['run'].append([int(x) for x in w[1:]])
        elif w[0] == 'stack':
            d['stacks'][int(w[1])] = [int(x, 16) for x in w[2:]]
    # A span says when a stack was first and last seen: it lasts until the next one, unless the thread was not seen for long.
    for spans in d['spans'].values():
        spans.sort()
        spans[:] = [(x, max(y, min(after[0], y + 10000)), state, stack) for (x, y, state, stack), after in zip(spans, spans[1:] + [(spans[-1][1],)])]
    return d


def grown(rows, start, end):
    """How much each counter of rows (time first) grew from start to end; between two rows it grows evenly."""
    def at(t):
        k = bisect.bisect_right(rows, t, key=lambda r: r[0])
        if k == 0 or k == len(rows):
            return rows[min(k, len(rows) - 1)][1:]
        x, y = rows[k - 1], rows[k]
        return [p + (q - p) * (t - x[0]) / (y[0] - x[0]) for p, q in zip(x[1:], y[1:])]
    return [q - p for p, q in zip(at(start), at(end))]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('stacks'); p.add_argument('--cache', required=True); p.add_argument('--dylib', action='append', default=[])
    p.add_argument('--bench'); p.add_argument('--thread', default=''); p.add_argument('--min', type=float, default=60); p.add_argument('--depth', type=int, default=14)
    a = p.parse_args()
    d = read(a.stacks)
    names = Names(a.cache, d['cache'], d['images'], dict(x.split('=', 1) for x in a.dylib))

    def shown(k):
        frames = d['stacks'].get(k, [])
        # The link register repeats the first caller once the function has a frame of its own.
        frames = [f for i, f in enumerate(frames) if i != 1 or len(frames) < 3 or f != frames[2]]
        return ' < '.join(names.lookup(f if i == 0 else f - 4) for i, f in enumerate(frames[:a.depth])) or '(not readable)'

    usual = {}      # where a thread is most of the time: its idle wait
    for t, spans in d['spans'].items():
        total = collections.Counter()
        for x, y, state, stack in spans:
            total[state, stack] += y - x + 1
        usual[t] = total.most_common(1)[0][0]

    def table(start, end, indent):
        idle = 0
        if d['task']:
            print(indent + 'the process: ' + ', '.join(f'{n:.0f} {what}' for n, what in zip(grown(d['task'], start, end), ('page faults', 'page-ins', 'copied pages', 'Mach calls', 'Unix calls', 'switches'))))
        if d['run']:
            ready, on = (x / 1000 for x in grown(d['run'], start, end))
            print(f'{indent}all its threads: runnable {ready:.1f} ms, on a core {on:.1f} ms, so {max(0, ready - on):.1f} ms waiting for a core')
        for t, (priority, name) in d['threads'].items():
            if a.thread not in name:
                continue
            total, busy = collections.Counter(), 0
            for x, y, state, stack in d['spans'][t]:
                part = min(y, end) - max(x, start)
                if part >= 0:
                    total[state, stack] += part
                    busy += part if state == 1 else 0
            if not total:
                continue
            if a.bench and not a.thread and list(total) == [usual[t]]:
                idle += 1
                continue
            text = ''
            if d['cpu'].get(t):
                used = [x / 1000 for x in grown(d['cpu'][t], start, end)]
                little = f'little cores {sum(used[2:]):.1f}, ' if len(used) == 4 else ''
                text = f'; on a core {sum(used):.1f} ms ({little}in the kernel {sum(used[1::2]):.1f})'
            print(f'{indent}thread {t} {name} (priority {priority}), runnable {busy / 1000:.1f} ms{text}')
            for (state, stack), us in total.most_common(4):
                if us >= 0.05 * (end - start):
                    print(f'{indent}  {us / 1000:7.1f} ms {STATE.get(state, state)}: {shown(stack)}')
        if idle:
            print(f'{indent}{idle} more threads were in their usual wait all the time')

    if a.bench:
        for line in open(a.bench):
            r = json.loads(line)
            begin = r['start_ns'] / 1000
            times = r['shown_us'] if isinstance(r['shown_us'], list) else json.loads(r['shown_us'])
            for x, y in zip(times, times[1:]):
                if y - x >= a.min * 1000:
                    print(f"\n== {r['label']} round {r['round']}: no new frame for {(y - x) / 1000:.0f} ms, from {x / 1000:.0f} ms after the touch")
                    table(begin + x, begin + y, '')
    else:
        spans = [s for v in d['spans'].values() for s in v]
        table(min(s[0] for s in spans), max(s[1] for s in spans), '')


if __name__ == '__main__':
    main()
