# Scalar replacement must cover the fused subscript forms (LOAD_SUBSCR_OP and
# LOAD_SUBSCR_BRANCH): `p[0] + p[1]` and `if p[0]:` on a list/tuple that never
# escapes. Semantics first, then (when os is available) that the JIT really
# replaced the allocation (this regressed silently once).

def add_items(n):
    total = 0
    for i in range(n):
        p = [i, 1]
        p[0] = i + 2
        total += p[0] + p[1]
    return total

def branch_items(n):
    hits = 0
    for i in range(n):
        t = (i % 3, i)
        if t[0]:
            hits += t[1] - i + 1
    return hits

for _ in range(3):
    assert add_items(1000) == sum([i + 3 for i in range(1000)])
    assert branch_items(999) == 666

# The fused read of a virtual must still honour a replaced __getitem__.
list_get = list.__getitem__
list.__getitem__ = lambda self, index: 10
assert add_items(5) == 5 * 20
list.__getitem__ = list_get
assert add_items(5) == sum([i + 3 for i in range(5)])

tuple_get = tuple.__getitem__
tuple.__getitem__ = lambda self, index: 0
assert branch_items(9) == 0
tuple.__getitem__ = tuple_get
assert branch_items(9) == 6

try:
    import os
except ImportError:
    os = None

import sys
if os is not None and sys.executable != '':
    child = 'sroa_fused_child.py'
    out = 'sroa_fused_child.txt'
    with open(child, 'w') as f:
        f.write('\n'.join([
            'def add_items(n):',
            '    total = 0',
            '    for i in range(n):',
            '        p = [i, 1]',
            '        p[0] = i + 2',
            '        total += p[0] + p[1]',
            '    return total',
            'assert add_items(200000) == 20000500000',
            '']))
    if sys.platform == 'win32':
        cmd = '"set TINYPY_JIT_STATS=1&& "' + sys.executable + '" ' + child + ' > ' + out + ' 2>&1"'
    else:
        cmd = 'TINYPY_JIT_STATS=1 "' + sys.executable + '" ' + child + ' > ' + out + ' 2>&1'
    code = os.system(cmd)
    with open(out, 'r') as f:
        report = f.read()
    os.remove(child)
    os.remove(out)
    assert code == 0, report
    if 'virtual_allocations=' in report:  # builds without the JIT print nothing
        count = int(report.split('virtual_allocations=')[1].split()[0])
        assert count >= 1, report
