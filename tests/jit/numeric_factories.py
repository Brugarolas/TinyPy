import gc
import math
import sys


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __add__(self, other):
        return Point(self.x + other.x, self.y + other.y)

    def __sub__(self, other):
        return Point(self.x - other.x, self.y - other.y)


def factory(a, b):
    return Point(a.x + b.x, a.y - b.y)


a, b = Point(2, 5), Point(3, 7)
for i in range(100):
    p = a + b
    assert (p.x, p.y) == (5, 12)
    assert (a - b).x == -1
    assert factory(a, b).y == -2
    assert p is not a and p is not b
p = a + b
q = a + b
p.x = 99
assert q.x == 5
assert a.x == 2 and b.x == 3

# Mixed numeric types, precision, signed zero, nonfinite values and overflow.
for x, y in [(1.25, 2), (2, 1.25), (1.25, 2.5), (0.0, -0.0),
             (-0.0, -0.0), (9007199254740993, 1),
             (9223372036854775807, 1), (-9223372036854775807 - 1, -1)]:
    aa, bb = Point(x, x), Point(y, y)
    p = aa + bb
    expected = x + y
    assert p.x == expected and type(p.x) is type(expected)
    q = aa - bb
    expected = x - y
    assert q.y == expected and type(q.y) is type(expected)
    if type(x) is float:
        assert math.copysign(1.0, p.x) == math.copysign(1.0, x + y)
        assert math.copysign(1.0, q.y) == math.copysign(1.0, x - y)
p = Point(float('inf'), float('nan')) + Point(1.0, 1.0)
assert math.isinf(p.x) and math.isnan(p.y)

# A field type mismatch must perform custom arithmetic exactly once, in order.
events = []


class Number:
    def __init__(self, label):
        self.label = label

    def __add__(self, other):
        gc.collect()
        events.append(self.label)
        return 40 + other


p = Point(Number('x'), Number('y')) + Point(2, 3)
assert (p.x, p.y) == (42, 43)
assert events == ['x', 'y']

del a.x
try:
    a + b
    assert False
except AttributeError:
    pass
a.x = 2
a.extra = ['grown shape']
assert (a + b).x == 5


# A read whose result is discarded still has to raise when its field is gone.
def with_dead_read(a, b):
    unused = a.extra
    return Point(a.x + b.x, a.y + b.y)


a.extra = 10
for i in range(100):
    assert with_dead_read(a, b).x == 5
del a.extra
try:
    with_dead_read(a, b)
    assert False
except AttributeError:
    pass


# Resolve constructor globals live, including an ordinary callable replacement.
Original = Point


class Replacement:
    def __init__(self, x, y):
        self.x, self.y = x, y


Point = Replacement
p = a + b
assert type(p) is Replacement and p.x == 5
Point = lambda x, y: (x, y)
assert a + b == (5, 12)
Point = Original
assert type(a + b) is Original

# Changes to initialization and descriptors invalidate the pure construction.
old_init = Point.__init__


def changed_init(self, x, y):
    events.append('init')
    old_init(self, x + 10, y)


Point.__init__ = changed_init
assert (a + b).x == 15
assert events == ['x', 'y', 'init']
Point.__init__ = old_init


def get_x(self):
    events.append('get')
    return 20


Point.x = property(get_x)
try:
    a + b
    assert False
except (AttributeError, TypeError):
    pass
assert events[-2:] == ['get', 'get']
del Point.x
assert (a + b).x == 5

# Reflected dispatch must not execute a NotImplemented-producing method twice.
class Left:
    def __add__(self, other):
        events.append('left')
        return NotImplemented


class Right:
    def __radd__(self, other):
        events.append('right')
        gc.collect()
        return 17


left, right = Left(), Right()
for i in range(100):
    assert left + right == 17
assert events[-4:] == ['left', 'right', 'left', 'right']


class Failing:
    def __add__(self, other):
        value = other + 1
        if other < 0:
            raise ValueError('operator failure')
        return value


failing = Failing()
for i in range(100):
    assert failing + i == i + 1
try:
    failing + (-2)
    assert False
except ValueError as exc:
    assert str(exc) == 'operator failure'
assert failing + 3 == 4


# Exercise rooted Python frames and interpreter resumption from a magic call.
class Inspect:
    def __add__(self, other):
        local = other + 3
        gc.collect()
        snapshot = locals()
        return snapshot['local']


for i in range(100):
    assert Inspect() + i == i + 3


class Recursive:
    def __add__(self, n):
        if n == 0:
            return 0
        return self + (n - 1)


r = Recursive()
for i in range(100):
    assert r + 5 == 0
limit = sys.getrecursionlimit()
sys.setrecursionlimit(40)
try:
    r + 100
    assert False
except RecursionError:
    pass
sys.setrecursionlimit(limit)
assert r + 3 == 0


# A closure's constructor binding cannot be read from its module namespace.
def make_factory(ctor):
    def closed(a, b):
        return ctor(a.x + b.x, a.y + b.y)
    return closed


closed = make_factory(Replacement)
for i in range(100):
    p = closed(a, b)
    assert type(p) is Replacement and (p.x, p.y) == (5, 12)


# Keep the GC safepoint when a compiled operator is entered through py_call.
# Its constructor may be changed by the collection callback before allocation.
if hasattr(gc, 'setup_debug_callback'):
    def collecting_init(self, x, y):
        events.append('collected-init')
        original_init(self, x + 100, y)

    def on_collection(phase, detail):
        if phase == 'start':
            GCPoint.__init__ = collecting_init

    class GCPoint:
        def __init__(self, x, y):
            self.x = x
            self.y = y

        def __add__(self, other):
            return GCPoint(self.x + other.x, self.y + other.y)

    original_init = GCPoint.__init__
    ga, gb = GCPoint(1, 2), GCPoint(3, 4)
    for i in range(100):
        assert (ga + gb).x == 4
    gc.disable()
    garbage = [[] for i in range(gc.stats()['threshold'] + 100)]
    gc.setup_debug_callback(on_collection)
    gc.enable()
    p = ga + gb
    gc.setup_debug_callback(None)
    GCPoint.__init__ = original_init
    assert p.x == 104 and p.y == 6
    assert events[-1] == 'collected-init'
    garbage = None
    gc.collect()
