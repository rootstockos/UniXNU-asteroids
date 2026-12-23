#!/usr/bin/env python3
"""Evaluate `live profile`: where a process's main thread spends its time, in the kernel and outside, and on which core.

    profile-names.py RECORDING --cache dyld_shared_cache_arm64e --kernel kernel.macho [--bench rows.jsonl --label app.open [--from MS]] [--top N]

With --bench: from --from ms after the touch (default 0) to the first GPU job of at least 55 % of the gesture's usual large job, each round
and the mean of all but the first. Without: the whole recording. Every sample stands for one sampling interval.
A recording without kernel stacks: a thread caught in the kernel notes its user stack when it leaves, once for the whole stay. With `calls`
those are told apart and the time in the kernel is that of the calls; without, they count as user code.
"""
import argparse, bisect, collections, importlib.util, json, struct
from pathlib import Path

spec = importlib.util.spec_from_file_location('names', Path(__file__).with_name('stacks-names.py'))
names_module = importlib.util.module_from_spec(spec); spec.loader.exec_module(names_module)
SWITCH, HANDOFF, READY = 0x01400000, 0x01400008, 0x01400018      # class, subclass, number << 2
FAULT = {1: 'zero fill', 2: 'page-in', 3: 'copy on write', 4: 'in memory already', 5: 'new page, not cleared', 6: 'guard', 7: 'page-in, invalid', 8: 'page-in, cached', 9: 'compressor', 10: 'swap'}


def read(path):
    data = Path(path).read_bytes()
    at, d = 0, dict(threads={}, others={}, images=[], cache=0, clock=(1, 1), every=1000, kernel=True)
    while True:
        end = data.index(b'\n', at)
        line = data[at:end].decode(errors='replace'); at = end + 1
        w = line.split()
        if w[0] == 'events':
            count, size = int(w[1]), int(w[2])
            break
        if w[0] == 'cache': d['cache'] = int(w[1], 16)
        elif w[0] == 'clock': d['clock'] = int(w[1]), int(w[2])
        elif w[0] == 'every': d['every'] = int(w[1])
        elif w[0] == 'stacks': d['kernel'] = 'kernel' in w
        elif w[0] == 'image': d['images'].append((int(w[1], 16), line.split(' ', 2)[2]))
        elif w[0] == 'thread': d['threads'][int(w[1])] = ' '.join(w[3:])
        elif w[0] == 'other': d['others'][int(w[1])] = ' '.join(w[2:])
    if size != 56 or len(data) - at < count * size:
        raise SystemExit(f'{path}: {count} records announced, {(len(data) - at) // 56} there')
    n, m = d['clock']
    d['events'] = [(t * n / m / 1000, a, b, c, e, thread, code, cpu) for t, a, b, c, e, thread, code, cpu in struct.iter_unpack('<6QII', data[at:at + count * size])]
    d['main'] = next(iter(d['threads']))
    return d


CALLS = {0x040c: 'unix', 0x010c: 'mach', 0x0103: 'exception', 0x0105: 'interrupt'}


def samples(events, thread, kernel=True):
    """[time us, kernel frames, user frames] of a thread; the user part arrives when it leaves the kernel. Recorded without kernel stacks:
    None for the kernel frames when the thread had just come out of a call."""
    out, waiting, open_, left = [], collections.deque(), None, None
    for t, a, b, c, e, who, code, cpu in events:
        if who == thread and code >> 16 in CALLS and code & 2: left = CALLS[code >> 16]
        if who != thread or code >> 16 != 0x2502:
            continue
        number = code >> 2 & 0x3fff
        if number == 5: open_ = [t, [], None]; out.append(open_); waiting.append(open_); room = b; into = open_[1]
        elif number == 6 and not kernel: into, room, open_ = [], b, True; out.append([t, None if left not in (None, 'interrupt') else [], into])
        elif number == 6 and waiting:
            into, room = [], b
            for s in waiting: s[2] = into                       # one user stack for all samples of the same stay in the kernel
            waiting.clear()
        elif number in (3, 4) and open_ is not None:
            part = [x & 0x7fffffffffff if number == 4 else x for x in (a, b, c, e)][:max(0, room)]   # user return addresses are signed
            into.extend(part); room -= len(part)
    for s in out:
        if s[1] and len(s[1]) > 1: s[1] = [s[1][0], *s[1][1:-1]]          # the last word is the link register, noted twice
    return out


def cores(events, thread):
    """[start, end, cpu] on a core and [ready, on] waits for one."""
    on, waits, since, ready = [], [], None, None
    for t, a, b, c, e, who, code, cpu in events:
        kind = code & ~3
        if kind in (SWITCH, HANDOFF):
            if who == thread and since: on.append((since[0], t, since[1])); since = None
            if b == thread:
                since = (t, cpu)
                if ready is not None: waits.append((ready, t))
                ready = None
        elif kind == READY and a == thread: ready = t
    return on, waits


def pairs(events, thread):
    """[start, end, kind, number] of system calls, exceptions and interrupts on the thread."""
    out, begun = [], {}
    for t, a, b, c, e, who, code, cpu in events:
        kind = CALLS.get(code >> 16)
        if who != thread or not kind: continue
        key = kind, code >> 2 & 0x3fff
        if code & 1: begun[key] = t
        elif code & 2 and key in begun: out.append((begun.pop(key), t, *key))
    return out


def inside(rows, x, y): return sum(max(0, min(y, r[1]) - max(x, r[0])) for r in rows)


def union(rows):
    out = []
    for a, b in sorted((r[0], r[1]) for r in rows):
        if out and a <= out[-1][1]: out[-1][1] = max(out[-1][1], b)
        else: out.append([a, b])
    return out


def first_picture(r):
    jobs = r['jobs_us'] if isinstance(r['jobs_us'], list) else json.loads(r['jobs_us'])
    size = sorted(b - a for a, b in jobs)[int(len(jobs) * .8)]
    return next(a for a, b in jobs if b - a >= .55 * size and a > 0)


def measure(d, x, y, state=None):
    """The figures of one window, all in ms."""
    main, step = d['main'], d['every'] / 1000
    state = state if state is not None else {}
    if not state: state.update(samples=samples(d['events'], main, d['kernel']), cores=cores(d['events'], main), pairs=pairs(d['events'], main), times=[e[0] for e in d['events']])
    on, waits = state['cores']
    m = collections.Counter(window=(y - x) / 1000, on_core=inside(on, x, y) / 1000, waiting=inside(waits, x, y) / 1000)
    mine = [s for s in on if s[1] > x and s[0] < y]
    m['moved'] = sum(p[2] != q[2] for p, q in zip(mine, mine[1:])); m['turns'] = len(mine)
    for s in mine: m['core', s[2]] += (min(y, s[1]) - max(x, s[0])) / 1000
    kernel, users, libraries, entries = (collections.Counter() for _ in range(4))
    for t, k, u in state['samples']:
        if not x <= t < y: continue
        if k is not None: m['kernel' if k else 'user'] += step
        for f in dict.fromkeys(k or ()): kernel[f] += step
        if k != [] and u: entries[tuple(u[:2])] += step
        if k == [] and u: users[u[0]] += step
    if not d['kernel']:
        rows = union(p for p in state['pairs'] if p[0] < y and p[1] > x)
        m['kernel'] = sum(inside(rows, max(x, s[0]), min(y, s[1])) for s in mine) / 1000
    calls = collections.defaultdict(lambda: [0, 0.0])
    for a, b, kind, number in state['pairs']:
        if a < y and b > x:
            calls[kind, number][0] += 1; calls[kind, number][1] += inside([s for s in mine if s[1] > a and s[0] < b], max(a, x), min(b, y)) / 1000
    faults = collections.Counter()
    lo, hi = bisect.bisect_left(state['times'], x), bisect.bisect_left(state['times'], y)
    last, busy = {}, collections.Counter()
    for t, a, b, c, e, who, code, cpu in d['events'][lo:hi]:
        if who == main and code >> 16 == 0x0132: faults[('shared cache' if code >> 2 & 15 == 5 else 'file' if code >> 2 & 15 == 4 else 'memory'), b & 255] += 1
        if code & ~3 in (SWITCH, HANDOFF):
            busy[cpu, who] += t - last.get(cpu, x); last[cpu] = t
    return m, kernel, users, entries, calls, faults, busy


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('recording'); p.add_argument('--cache'); p.add_argument('--kernel'); p.add_argument('--bench'); p.add_argument('--label')
    p.add_argument('--from', dest='start', type=float, default=0); p.add_argument('--top', type=int, default=25)
    a = p.parse_args()
    d = read(a.recording)
    names = names_module.Names(a.cache, d['cache'], d['images'], {}) if a.cache else None
    user = lambda f: names.lookup(f) if names else hex(f)
    if a.kernel:
        starts, table = (names or names_module.Names.__new__(names_module.Names)).symbols('kernel', a.kernel) if names else ([], [])
        kernel_name = lambda f: table[bisect.bisect_right(starts, f) - 1] if starts and f >= starts[0] else hex(f)
    else:
        kernel_name = hex
    state, windows = {}, []
    if a.bench:
        for line in open(a.bench):
            r = json.loads(line)
            if r['label'] == a.label: windows.append((r['round'], r['start_ns'] / 1000 + a.start * 1000, r['start_ns'] / 1000 + first_picture(r)))
        windows = [w for w in windows if d['events'] and w[1] >= d['events'][0][0] and w[2] <= d['events'][-1][0]]
    else:
        windows = [(1, d['events'][0][0], d['events'][-1][0])]
    if not windows: raise SystemExit('no round lies within the recording')
    total = [collections.Counter() for _ in range(5)]; calls = collections.defaultdict(lambda: [0, 0.0]); busy = collections.Counter(); counted = 0
    for number, x, y in windows:
        m, k, u, e, c, f, b = measure(d, x, y, state)
        where = ', '.join(f'cpu{q[1]} {v:.0f}' for q, v in sorted((q, v) for q, v in m.items() if isinstance(q, tuple)))
        print(f"round {number}: {m['window']:.0f} ms; on a core {m['on_core']:.1f} ({where}; {m['turns']} turns, {m['moved']} moves), waited for one {m['waiting']:.1f}; sampled user {m['user']:.1f}, kernel " + (f"{m['kernel']:.1f}" + ('' if d['kernel'] else ' by its calls') if d['kernel'] or state['pairs'] else 'not recorded'))
        if number < 1 or (number == min(w[0] for w in windows) and len(windows) > 2): continue
        counted += 1
        for t, part in zip(total, (m, k, u, e, f)): t.update(part)
        busy.update(b)
        for q, (n, ms) in c.items(): calls[q][0] += n; calls[q][1] += ms
    m, k, u, e, f = total
    print(f'\nmean of {counted} rounds, ms')
    if d['kernel']: print('in the kernel, with everything below it:'); [print(f'  {v / counted:6.2f}  {kernel_name(q)}') for q, v in k.most_common(a.top)]
    print('user code that was in the kernel:' if d['kernel'] else 'user code that had just come out of a call:'); [print(f'  {v / counted:6.2f}  ' + ' < '.join(user(x) for x in q)) for q, v in e.most_common(a.top)]
    print('calls, exceptions, interrupts of the main thread (time on a core):')
    for q, (n, ms) in sorted(calls.items(), key=lambda q: -q[1][1])[:a.top]: print(f'  {ms / counted:6.2f}  {n / counted:6.1f} times  {q[0]} {q[1]}')
    print('page faults: ' + (', '.join(f'{q[0]}, {FAULT.get(q[1], q[1])} {n / counted:.1f}' for q, n in f.most_common()) or 'none noted'))
    library = collections.Counter()
    for q, v in u.items(): library[user(q).rsplit('(', 1)[-1].rstrip(')') if names else hex(q >> 24)] += v
    print('user code by library:'); [print(f'  {v / counted:6.2f}  {q}') for q, v in library.most_common(a.top)]
    leaf = collections.Counter()
    for q, v in u.items(): leaf[user(q)] += v
    print('user code by function:'); [print(f'  {v / counted:6.2f}  {q}') for q, v in leaf.most_common(a.top)]
    who = collections.Counter()
    for (cpu, thread), us in busy.items(): who[cpu, d['others'].get(thread, 'this process' if thread in d['threads'] else '?')] += us / 1000
    print('who had the cores:')
    for cpu in sorted({q[0] for q in who}): print(f'  cpu{cpu} ' + ', '.join(f'{n} {v / counted:.1f}' for (c, n), v in who.most_common() if c == cpu and v / counted >= 1))


if __name__ == '__main__':
    main()
