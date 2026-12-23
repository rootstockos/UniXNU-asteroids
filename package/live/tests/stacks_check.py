"""The recording of stacks_host against what its threads do."""
import importlib.util, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location('names', Path(__file__).parent.parent / 'stacks-names.py')
names = importlib.util.module_from_spec(spec); spec.loader.exec_module(names)
d = names.read(sys.argv[1])
spin, touch, nap = [int(x) for line in open(sys.argv[1]) if line.startswith('ids ') for x in line.split()[1:]]
start, end = d['task'][0][0] + 50000, d['task'][-1][0] - 50000
def used(t):
    return [x / (end - start) for x in names.grown(d['cpu'][t], start, end)] if d['cpu'].get(t) else [0, 0]
for t in (spin, touch):
    rows = d['cpu'][t]
    assert len(rows) > 50 and all(b[0] > a[0] and all(q >= p for p, q in zip(a[1:], b[1:])) and sum(b[1:]) - sum(a[1:]) <= (b[0] - a[0]) * 1.1 + 300 for a, b in zip(rows, rows[1:])), rows[:3]
s, f = used(spin), used(touch)
assert sum(s) > .3 and sum(s[::2]) > .9 * sum(s), s              # computes: nearly all of it user time
assert sum(f) > .3 and sum(f[1::2]) > .4 * sum(f), f              # faults: much of it in the kernel
assert sum(used(nap)) < .01, used(nap)
assert names.grown(d['task'], start, end)[0] > 1000
ready, on = (x / (end - start) for x in names.grown(d['run'], start, end))
assert abs(on - sum(s) - sum(f)) < .25 and on * .95 < ready < on + 1, (ready, on)   # runnable: the time on a core and the wait for one
assert names.grown([[0, 0], [10, 100]], 5, 20) == [50]
print(f'cpu time per thread, {len(s)} values: ok (runnable {100 * ready:.0f} %, on a core {100 * on:.0f} %; computing {100 * sum(s):.0f} %, faulting {100 * sum(f):.0f} % of the time on a core, {100 * sum(f[1::2]) / sum(f):.0f} % of that in the kernel)')
