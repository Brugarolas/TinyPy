"""Descriptor ICs, compiled callers, mutations, and object virtualization."""


class Field:
    def __get__(self, obj, owner):
        if obj is None:
            return self
        return obj._x

    def __set__(self, obj, value):
        obj._x = value


class Box:
    x = Field()

    def __init__(self, value):
        self.x = value


def update(obj, n):
    total = 0
    for i in range(n):
        obj.x = i
        total += obj.x
    return total


box = Box(0)
for _ in range(80):
    assert update(box, 100) == 4950


def changed_get(self, obj, owner):
    return obj._x + 10


Field.__get__ = changed_get
assert update(box, 100) == 5950


def changed_set(self, obj, value):
    obj._x = value * 2


Field.__set__ = changed_set
assert update(box, 100) == 10900
del Field.__set__
assert update(box, 100) == 4950  # Instance writes now shadow the getter.
Field.__set__ = changed_set
assert update(box, 100) == 10900  # Data descriptor beats that existing slot.
del Field.__get__
assert update(box, 100) == 9900  # The old instance slot remains visible.
Field.__get__ = changed_get
assert update(box, 100) == 10900
Box.x = 4
assert update(box, 100) == 4950
Box.x = Field()
assert update(box, 100) == 10900


class Plain:
    def __init__(self, value):
        self.x = value


def build(value):
    p = Plain(value)
    p.x = value + 1
    return p.x * 2


def read(p):
    return p.x


plain = Plain(5)
for i in range(80):
    assert build(i) == (i + 1) * 2
    assert read(plain) == 5
# Neither the inliner nor scalar replacement may bypass a new descriptor.
Plain.x = Field()
for i in range(80):
    assert build(i) == ((i + 1) * 2 + 10) * 2
plain.x = 7
assert read(plain) == 24


class Lazy:
    def __get__(self, obj, owner):
        obj.x = obj.seed * 2
        return obj.x


class LazyBox:
    x = Lazy()

    def __init__(self, seed):
        self.seed = seed


for i in range(80):
    obj = LazyBox(i)
    assert read(obj) == i * 2
    obj.x = i * 3
    assert read(obj) == i * 3
    del obj.x
    assert read(obj) == i * 2


calls = []


def final_set(self, obj, value):
    calls.append(value)
    obj._x = value
    if value == 50:
        Field.__get__ = lambda self, obj, owner: obj._x + 1000


Field.__get__ = lambda self, obj, owner: obj._x
Field.__set__ = final_set
assert update(box, 100) == 4950 + 50 * 1000
assert calls == list(range(100))


# Straight-line accessors can be inlined by the native attribute emitters.
class Forward:
    def __get__(self, obj, owner):
        return obj._value

    def __set__(self, obj, value):
        obj._value = value


class Container:
    x = Forward()

    def __init__(self):
        self._value = 0


def store_read(obj, value):
    obj.x = value
    return obj.x


def load(obj):
    return obj.x


container = Container()
for i in range(80):
    assert store_read(container, i) == i
    assert load(container) == i

# The native setter must retain the old-to-young reference write barrier.
import gc
gc.collect()
store_read(container, [1, 2, 3])
if hasattr(gc, "collect_minor"):
    gc.collect_minor()
else:
    gc.collect()
assert load(container) == [1, 2, 3]

# Different shapes and deleted backing fields take the original descriptor.
container.extra = 1
assert store_read(container, "new shape") == "new shape"
del container._value
try:
    load(container)
    assert False
except AttributeError:
    pass
assert store_read(container, 7) == 7

intercepted = []


def inner_set(obj, value):
    intercepted.append(value)


Container._value = property(lambda obj: 456, inner_set)
assert store_read(container, 99) == 456
assert intercepted == [99]


class ForwardRead:
    def __get__(self, obj, owner):
        return obj._value


class ReadContainer:
    x = ForwardRead()

    def __init__(self):
        self._value = 9


def read_nondata(obj):
    return obj.x


nondata = ReadContainer()
for _ in range(80):
    assert read_nondata(nondata) == 9
nondata.x = 23
assert read_nondata(nondata) == 23
del nondata.x
assert read_nondata(nondata) == 9

# Tracing must observe the getter/setter bodies after their caller compiled.
try:
    import tinypy
except ImportError:
    tinypy = None
if tinypy is not None:
    tinypy.profiler_begin()
    assert read_nondata(nondata) == 9
    report = tinypy.profiler_report()
    records = [v for k, v in report["records"].items() if k.endswith("descriptors.py")]
    assert records
    # A line event in __get__, not only in the caller, must be present.
    assert any([line == 192 and count > 0 for line, count, elapsed in records[0]])
