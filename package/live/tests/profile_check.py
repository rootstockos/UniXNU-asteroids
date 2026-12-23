# The story of profile_host.m must come out as told: python3 profile_check.py RECORDING
import importlib.util, sys
from pathlib import Path
spec = importlib.util.spec_from_file_location('p', Path(__file__).parent.parent / 'profile-names.py'); p = importlib.util.module_from_spec(spec); spec.loader.exec_module(p)
d = p.read(sys.argv[1]); assert d['others'] == {77: 'backboardd'}, d['others']
x = 5000000.0; m, kernel, users, entries, calls, faults, busy = p.measure(d, x, x + 10000)
near = lambda a, b: abs(a - b) < 0.02
assert near(m['on_core'], 8.9) and near(m['waiting'], 0.6) and m['moved'] == 1 and near(m['core', 5], 5.9) and near(m['core', 6], 3), m
if d['kernel']:
    assert near(m['user'], 3) and near(m['kernel'], 2), m
    assert dict(kernel) == {101: 1, 102: 2, 103: 1}, kernel
    assert dict(users) == {11: 3} and dict(entries) == {(21, 22): 2}, (users, entries)
else:                                                               # one user stack for the stay in the kernel, whose time is that of the calls
    assert near(m['user'], 3) and near(m['kernel'], 2.05) and not kernel, (m, kernel)
    assert dict(users) == {11: 3} and dict(entries) == {(21, 22): 1}, (users, entries)
assert calls['unix', 20][0] == 1 and near(calls['unix', 20][1], 2) and near(calls['exception', 0x124][1], .05) and ('unix', 9) not in calls, dict(calls)
assert dict(faults) == {('shared cache', 4): 1}, faults
m = p.measure(d, x + 2500, x + 4500)[0]; assert near(m['on_core'], 2) and near(m['user'], 1) and near(m['kernel'], 1 if d['kernel'] else 1.3), m
print('profile: the pretended recording comes out as told, ' + ('with' if d['kernel'] else 'without') + ' kernel stacks')
