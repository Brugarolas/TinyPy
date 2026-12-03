import gc
import math


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __add__(self, other):
        return Point(self.x + other.x, self.y + other.y)

    def __sub__(self, other):
        return Point(self.x - other.x, self.y - other.y)


class Number:
    def __radd__(self, other):
        gc.collect()
        events.append(other)
        return other + 7


class Failing:
    def __radd__(self, other):
        events.append(other)
        raise ValueError('virtual input')


class Reordered:
    def __init__(self, x, y):
        self.y = y
        self.x = x

    def __add__(self, other):
        return Reordered(self.x + other.x, self.y + other.y)


class Replacement:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class LeftPoint(Point):
    pass


# Compile the callees before their callers: their field plans drive escape analysis.
base = Point(10, 20)
for i in range(100):
    warm = Point(1, 2)
    assert (base + warm).x == 11
    assert (base - warm).y == 18


def right(value):
    return base + Point(value, value)


def left(value):
    return Point(value, value) - base


def same(value):
    p = Point(value, value)
    return p + p


def two(value):
    return Point(value, value) + Point(2, 3)


def joined(value, choose):
    if choose:
        p = Point(value, 2)
    else:
        p = Point(3, value)
    return base + p


def swapped(value, flip):
    p = Point(value, value)
    if flip:
        a = p
        b = base
    else:
        a = base
        b = p
    return a - b


def accumulate(n):
    p = Point(0, 0)
    for i in range(n):
        p += Point(1, 2)
    return p


def polymorphic(a, value, construct):
    if construct:
        p = Point(value, value)
    else:
        p = value
    return a + p


def alias_paths(n, escape_at):
    saved = None
    total = 0
    for i in range(n):
        p = Point(i, 2)
        alias = p
        p.y = 3
        result = base + p
        # A later escape must publish the original object, once, to all aliases.
        if i == escape_at:
            saved = [alias, p, result]
            assert saved[0] is saved[1]
            assert result is not p
            alias.x = 100
        total += p.x + result.y
    return total, saved


field_override = property(lambda self: 70, lambda self, value: None)


def inspect_or_change(value, action):
    p = Point(value, 2)
    if action == 1:
        snapshot = locals()
        snapshot['p'].x = 100
    elif action == 2:
        Point.__add__ = observe
    elif action == 3:
        Point.x = field_override
    return base + p


def observe(self, other):
    gc.collect()
    events.append(other)
    return other


def altered_init(self, x, y):
    events.append('init')
    self.x = x + 100
    self.y = y


def change_init(value, change):
    p = Point(value, 2)
    if change:
        Point.__init__ = altered_init
    return base + p


def gc_pending(value, enable):
    if enable:
        gc.enable()
    return base + Point(value, value)


for i in range(100):
    assert inspect_or_change(i, 0).x == i + 10
    assert change_init(i, False).x == i + 10
    assert gc_pending(i, False).x == i + 10
    assert polymorphic(base, i, True).x == i + 10
    assert right(i).x == i + 10
    assert left(i).y == i - 20
    assert same(i).x == i * 2
    assert two(i).y == i + 3
    assert joined(i, True).x == i + 10
    assert joined(i, False).y == i + 20
    assert swapped(i, True).x == i - 10
    assert swapped(i, False).y == 20 - i
p = accumulate(20000)
assert (p.x, p.y) == (20000, 40000)
# The same bytecode site can later quicken for real int/float operands.
for i in range(100):
    assert polymorphic(10, i, False) == i + 10
assert polymorphic(base, 3, True).x == 13
for i in range(100):
    assert polymorphic(10.5, i, False) == i + 10.5
assert polymorphic(base, 3, True).y == 23
for _ in range(3):
    assert alias_paths(400, -1) == (sum(range(400)) + 400 * 23, None)
total, saved = alias_paths(400, 350)
assert total == sum(range(400)) + 400 * 23 - 350 + 100
assert saved[0].x == 100 and saved[2].x == 360

# Numeric guard failure must materialize the input before custom arithmetic.
events = []
p = right(Number())
assert (p.x, p.y) == (17, 27) and events == [10, 20]
try:
    right(Failing())
    assert False
except ValueError as exc:
    assert str(exc) == 'virtual input'
assert events == [10, 20, 10]
assert right(1).y == 21

for value in [1.25, -0.0, 9223372036854775807, -9223372036854775807 - 1]:
    p = right(value)
    q = left(value)
    assert p.x == 10 + value and q.y == value - 20
    assert type(p.x) is type(10 + value)
    assert same(value).x == value + value
assert math.copysign(1.0, same(-0.0).x) == -1.0

# Real operand shape changes must not invalidate virtual field indexing.
base.extra = 99
assert right(3).x == 13
del base.x
try:
    right(3)
    assert False
except AttributeError:
    pass
base.x = 10
assert right(3).x == 13

# The constructor's field order can differ from another object's cached shape.
rb = Reordered(10, 20)
del rb.y
rb.y = 20
for i in range(100):
    assert (rb + rb).x == 20


def reordered(value):
    return Reordered(value, 2) + rb


for i in range(100):
    assert reordered(i).x == i + 10
    assert reordered(i).y == 22

# Calls between construction and use may inspect or mutate a virtual object.
for i in range(100):
    assert inspect_or_change(i, 0).x == i + 10
assert inspect_or_change(3, 1).x == 110
original_add = Point.__add__
p = inspect_or_change(3, 2)
assert p is events[-1] and p.x == 3
Point.__add__ = original_add
p = inspect_or_change(3, 3)
assert p.x == 70 and p.y == 22
del Point.x

# A method changed after compilation must use normal NotImplemented dispatch.
def decline(self, other):
    events.append('left')
    return NotImplemented


def reflected(self, other):
    events.append('right')
    return self


saved_base = base
base = LeftPoint(10, 20)
Point.__add__ = decline
Point.__radd__ = reflected
p = right(9)
assert p.x == 9 and events[-2:] == ['left', 'right']
Point.__add__ = original_add
del Point.__radd__
base = saved_base
assert right(9).x == 19

# A constructor global rebound after compilation is also guarded.
OriginalPoint = Point
Point = Replacement
p = right(4)
assert type(p) is Replacement and (p.x, p.y) == (14, 24)
Point = OriginalPoint

# Replacing __init__ while a temporary is alive must not reinitialize it.
for i in range(100):
    assert change_init(i, False).x == i + 10
original_init = Point.__init__
p = change_init(3, True)
assert p.x == 113 and events[-1] == 'init'
Point.__init__ = original_init

# Preserve the constructor CALL's pending GC safepoint even when it is elided.
if hasattr(gc, 'setup_debug_callback'):
    def on_collection(phase, detail):
        if phase == 'start':
            Point.__init__ = altered_init

    gc.disable()
    garbage = [[] for i in range(gc.stats()['threshold'] + 100)]
    gc.setup_debug_callback(on_collection)
    p = gc_pending(3, True)
    gc.setup_debug_callback(None)
    Point.__init__ = original_init
    assert p.x == 213  # Both the input and result use the changed constructor.
    garbage = None
    gc.collect()

print('virtual_factories ok')
