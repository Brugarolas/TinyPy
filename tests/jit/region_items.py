"""list/tuple[int] inside native regions (ITEM_ADDR / ITEM_LOAD).

The interpreter's profile picks the container type; the region checks it, the
index range and the item type, and resumes the interpreter otherwise.
"""

values = tuple(range(256))
floats = [i * 0.5 for i in range(64)]


def scan(seq, n):
    total = 0
    for i in range(n):
        total += seq[i & 255]
    return total


def scan_back(seq, n):
    total = 0
    for i in range(n):
        total += seq[-1 - (i & 255)]
    return total


def scan_float(seq, n):
    total = 0.0
    for i in range(n):
        total += seq[i & 63] * 2.0
    return total


for _ in range(20):
    assert scan(values, 2560) == 10 * sum(range(256))
    assert scan(list(values), 2560) == 10 * sum(range(256))
    assert scan_back(values, 2560) == 10 * sum(range(256))
    assert scan_float(floats, 640) == 10 * sum(floats) * 2.0

# Ints read by a float operation convert; a str leaves through the guard.
mixed = list(range(256))
assert scan_float(mixed, 64) == sum(range(64)) * 2.0
odd = list(range(256))
odd[100] = 'x'
try:
    scan(odd, 200)
    assert False
except TypeError:
    pass
odd[100] = 2.5
assert scan(odd, 256) == sum(range(256)) - 100 + 2.5


# Out of range mid-loop: IndexError from the interpreter.
def bounded(seq, n):
    total = 0
    for i in range(n):
        total += seq[i]
    return total


for _ in range(20):
    assert bounded(values, 256) == sum(range(256))
try:
    bounded(values, 300)
    assert False
except IndexError:
    pass
try:
    scan_back([1, 2, 3], 10)
    assert False
except IndexError:
    pass


# The list changes in a hole: its length and storage are read every time.
def grow(n):
    seq = [0]
    total = 0
    for i in range(n):
        seq.append(i)
        total += seq[-1] + seq[0]
    return total, len(seq)


for _ in range(20):
    assert grow(1000) == (sum(range(1000)), 1001)


# Objects are copied into their register: a method call on them.
class Box:
    def __init__(self, v):
        self.v = v

    def get(self):
        return self.v


boxes = [Box(i) for i in range(32)]


def call_items(seq, n):
    total = 0
    for i in range(n):
        item = seq[i & 31]
        total += item.v
    return total


for _ in range(20):
    assert call_items(boxes, 320) == 10 * sum(range(32))


# A module-level loop over a global container.
acc = 0
for i in range(5000):
    acc += values[i & 255]
assert acc == sum(values) * 19 + sum(range(5000 - 19 * 256))


# A container the region never writes has its type checked once per entry;
# one written inside the loop is checked at every access, and changes made
# by holes (calls, exec, class changes) are seen when the region re-enters.
def swapped(n):
    seq = list(range(256))
    other = tuple(range(256))
    total = 0
    for i in range(n):
        if i == n // 2:
            seq = other
        total += seq[i & 255]
    return total


rebound = list(range(256))


def rebind_global(i):
    global rebound
    if i == 100:
        rebound = 'x' * 256


def global_rebound(n):
    total = 0
    for i in range(n):
        rebind_global(i)
        v = rebound[i & 255]
        total += v if type(v) is int else 1
    return total


def exec_rebinds():
    x = 0
    exec('x = 1')  # TinyPy's exec rebinds the caller's locals, CPython's does not
    return x == 1


def exec_rebound(n):
    seq = list(range(256))
    total = 0
    for i in range(n):
        if i == 50:
            exec('seq = tuple(range(0, 512, 2))')
        total += seq[i & 255]
    return total


class Bump:
    pass


def version_changes(seq, n):
    total = 0
    for i in range(n):
        if i % 64 == 0:
            Bump.x = i  # a new type_version
        total += seq[i & 255]
    return total


for _ in range(20):
    assert swapped(1024) == 4 * sum(range(256))
    rebound = list(range(256))
    assert global_rebound(256) == sum(range(100)) + 156
    assert exec_rebound(256) == sum(range(50)) + (sum(range(100, 512, 2)) if exec_rebinds() else sum(range(50, 256)))
    assert version_changes(values, 1024) == 4 * sum(range(256))
