# Virtual instances (hir_class.h, hir_ea.c): inside a versioned range loop,
# `p = C(a, b)` for a class whose __init__ only stores its arguments (or
# scalar constants) into attributes of self keeps p's fields in registers and
# builds the object only where something can observe it. Every case must
# behave as if the object existed.

class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


class Counter:
    def __init__(self, start):
        self.value = start
        self.count = 0
        self.ready = True
        self.parent = None
        self.scale = 1.5


def fields(obj):
    return [k for k, v in obj.__dict__.items()]


# Attribute order (TinyPy lists a shape's names from the last one): a
# materialized object must have the shape of one its class constructed.
POINT = fields(Point(0, 0))
COUNTER = fields(Counter(0))
_extended = Point(0, 0)
_extended.z = 0
POINT_Z = fields(_extended)
_partial = Point(0, 0)
del _partial.y
POINT_NO_Y = fields(_partial)


def summed(n):
    total = 0
    for i in range(n):
        p = Point(i, i + 1)
        total += p.x + p.y
    return total


def stored(n):
    total = 0
    for i in range(n):
        p = Point(i, 1)
        p.x = p.x * 2
        p.y = p.y + p.x
        total += p.x + p.y
    return total


def swapped(n):
    total = 0
    for i in range(n):
        p = Point(i, -i)
        p.x, p.y = p.y, p.x
        total += p.x * 10 + p.y
    return total


saved = None


def escapes(n):
    global saved
    total = 0
    for i in range(n):
        p = Point(i, i * i)
        if i == 2:
            saved = p
        total += p.x + p.y
    return total


def identity(n):
    hits = 0
    for i in range(n):
        p = Point(i, 0)
        if i == 1:
            q = p
        if i == 1:
            hits += (q is p) + (q.x == 1)
        hits += p.x
    return hits


def after_loop(n):
    for i in range(n):
        p = Point(i, i + 10)
        t = p.x + p.y
    return p, t


def constants(n):
    total = 0.0
    for i in range(n):
        c = Counter(i)
        total += c.value + c.count + c.ready + c.scale
        if c.parent is None:
            total += 1
    return total


def constant_store(n):
    total = 0
    for i in range(n):
        c = Counter(i)
        c.count = c.count + i
        total += c.value + c.count
    return total, c.count, fields(c)


def new_attribute(n):
    total = 0
    for i in range(n):
        p = Point(i, 2)
        p.z = 7
        total += p.x + p.z
    return total, fields(p)


def deleted(n):
    for i in range(n):
        p = Point(i, 3)
        s = p.x
        del p.y
    try:
        p.y
    except AttributeError:
        return s, fields(p)
    raise AssertionError('AttributeError expected')


class WithMethod:
    def __init__(self, a):
        self.a = a

    def twice(self):
        return self.a * 2


def method(n):
    total = 0
    for i in range(n):
        w = WithMethod(i)
        total += w.a
        if i == n - 1:
            total += w.twice()
    return total


def callee(obj):
    return obj.x


def passed(n):
    total = 0
    for i in range(n):
        p = Point(i, 1)
        total += p.y
        total += callee(p)
    return total


def seen_by_locals(n):
    out = []
    for i in range(n):
        p = Point(i, i + 1)
        q = locals()['p']
        out.append((type(q) is Point, q.x, q.y, fields(q)))
        out.append(p.x + p.y)
    return out


def rebound_by_exec(n):
    total = 0
    for i in range(n):
        p = Point(i, 1)
        exec('p = Point(100, 100)')
        total += p.x + p.y
    return total


def raises_in_arguments(n):
    total = 0
    for i in range(n):
        p = Point(i, 6 // (2 - i))
        total += p.x + p.y
    return total


def nested(n):
    total = 0
    for i in range(n):
        for j in range(n):
            p = Point(i, j)
            total += p.x * p.y
    return total


assert summed(5) == 25
assert stored(4) == 2 * 12 + 4
assert swapped(4) == sum([-i * 10 + i for i in range(4)])
assert escapes(5) == sum([i + i * i for i in range(5)])
assert type(saved) is Point and saved.x == 2 and saved.y == 4 and fields(saved) == POINT
assert identity(3) == 2 + 3
p, t = after_loop(3)
assert type(p) is Point and (p.x, p.y, t) == (2, 12, 14) and fields(p) == POINT
assert constants(3) == sum([i + 0 + 1 + 1.5 + 1 for i in range(3)])
assert constant_store(3) == (0 + 0 + 1 + 1 + 2 + 2, 2, COUNTER)
assert new_attribute(3) == (0 + 1 + 2 + 21, POINT_Z)
assert deleted(3) == (2, POINT_NO_Y)
assert method(4) == 6 + 6
assert passed(4) == 4 + 6
assert seen_by_locals(2) == [(True, 0, 1, POINT), 1, (True, 1, 2, POINT), 3]
assert rebound_by_exec(3) == 600  # TinyPy's exec rebinds the caller's locals
try:
    raises_in_arguments(4)
    raise AssertionError('ZeroDivisionError expected')
except ZeroDivisionError:
    pass
assert nested(3) == 9

# The class changes while the loop runs (from a call inside it): constructions
# after the change run the new __init__, earlier objects keep their fields.
def replace_init():
    def init(self, x, y):
        self.x = x * 100
        self.y = y
    Point.__init__ = init


original_init = Point.__init__


def class_changed(n):
    out = []
    for i in range(n):
        p = Point(i, 1)
        if i == 1:
            replace_init()
        out.append(p.x)
        q = p
    return out, q.x


result = class_changed(4)
Point.__init__ = original_init
assert result == ([0, 1, 200, 300], 300), result


# A property for a field appears while a virtual instance lives.
class Box:
    def __init__(self, v):
        self.v = v


def add_property():
    Box.v = property(lambda self: 42, lambda self, value: None)


def property_added(n):
    out = []
    for i in range(n):
        b = Box(i)
        if i == 1:
            add_property()
        out.append(b.v)
    return out


assert property_added(3) == [0, 42, 42]
del Box.v

# The global is rebound to another class by a call in the loop.
class Other:
    def __init__(self, x, y):
        self.x = -x
        self.y = -y


def rebind():
    global Point
    Point = Other


def global_rebound(n):
    out = []
    for i in range(n):
        p = Point(i, 1)
        out.append((type(p).__name__, p.x))
        if i == 1:
            rebind()
    return out


saved_point = Point
result = global_rebound(4)
Point = saved_point
assert result == [('Point', 0), ('Point', 1), ('Other', -2), ('Other', -3)], result


# Classes that do not qualify: everything as usual.
class Logged:
    log = []

    def __init__(self, x):
        Logged.log.append(x)
        self.x = x


class Slotted:
    @property
    def x(self):
        return self._x

    def __init__(self, x):
        self._x = x


class Child(Point):
    pass


def others(n):
    total = 0
    for i in range(n):
        a = Logged(i)
        b = Slotted(i)
        c = Child(i, 2)
        total += a.x + b.x + c.x + c.y
    return total


assert others(3) == 3 + 3 + 3 + 6 and Logged.log == [0, 1, 2]
assert type(Child(1, 2)) is Child


# Tracing started by a call inside the loop.
try:
    import tinypy
    profiling = hasattr(tinypy, 'profiler_begin')
except ImportError:
    profiling = False
if profiling:
    def traced_midway(n):
        total = 0
        for i in range(n):
            p = Point(i, 2)
            if i == 1:
                tinypy.profiler_begin()
            total += p.x * p.y
        tinypy.profiler_end()
        return total, fields(p)
    assert traced_midway(5) == (20, POINT)


# A class defined after the function: resolved when the function is first called.
def late(n):
    total = 0
    for i in range(n):
        v = Late(i)
        total += v.a
    return total


class Late:
    def __init__(self, a):
        self.a = a


assert late(4) == 6
