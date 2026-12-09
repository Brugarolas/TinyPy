# Numeric islands defer register writes. A guard failing in the middle of an
# island must still show the interpreter every value computed before it.


def chain(a, b, d):
    x = a + 1           # deferred local
    y = x * 2           # deferred local
    t = (y + b) * 3     # temporaries in between
    q = t // d          # d's type guard, zero divisor
    return x + y + q


def chain_reference(a, b, d):
    x = a + 1
    y = x * 2
    return x + y + (y + b) * 3 // d


for i in range(300):
    assert chain(i, 7, 5) == chain_reference(i, 7, 5)
# A float divisor fails the int guard after x and y were computed natively.
assert chain(10, 7, 2.5) == chain_reference(10, 7, 2.5)
assert chain(10, 7, 4) == chain_reference(10, 7, 4)
try:
    chain(3, 4, 0)
    assert False
except ZeroDivisionError:
    pass


# Overflow in the middle: the interpreter resumes at the multiplication and
# reads the deferred locals and temporaries written before it.
def overflow(a, b):
    x = a * 3
    y = x + b
    z = y * y
    w = z + x
    return x, y, z, w


expected = overflow(2 ** 31, 5)     # executed once, cold
for i in range(300):
    r = overflow(i, 5)
    assert r[0] == i * 3 and r[1] == i * 3 + 5
assert overflow(2 ** 31, 5) == expected


# Float islands: deferred float results and the zero-divisor guard.
def ratio(a, b, c):
    s = a * 1.5
    t = s + b
    u = t / c
    return s, t, u


for i in range(300):
    assert ratio(float(i), 2.0, 4.0) == (i * 1.5, i * 1.5 + 2.0, (i * 1.5 + 2.0) / 4.0)
try:
    ratio(1.0, 2.0, 0.0)
    assert False
except ZeroDivisionError:
    pass
assert ratio(1.0, 2.0, 4) == (1.5, 3.5, 0.875)


# Comparison results (bools) deferred into locals, then a failing guard.
def flags(a, b, k):
    lt = a < b
    ge = a >= b
    m = a * k
    return lt, ge, m


for i in range(300):
    assert flags(i, 150, 3) == (i < 150, i >= 150, i * 3)
assert flags(5, 3, 1.5) == (False, True, 7.5)


# A loop whose body is one island: the loop-carried locals are written back
# whenever the loop leaves native code (periodic polling, exits).
def accumulate(n):
    total = 0
    sq = 0
    i = 0
    while i < n:
        sq = i * i
        total = total + sq
        i = i + 1
    return total, sq, i


assert accumulate(10000) == (sum([i * i for i in range(10000)]), 9999 * 9999, 10000)


def mixed_types(values):
    out = []
    for v in values:
        a = v + 1
        b = a * 2
        out.append(b - v)
    return out


ints = list(range(200))
assert mixed_types(ints) == [v + 2 for v in ints]
assert mixed_types([1, 2.5, 3, 'x' if False else 4]) == [3, 4.5, 5, 6]


def effect_read(items, i):
    before = i + 1
    value = items[i]
    return before + value


def effect_write(items, i):
    value = i + 1
    items[i] = value
    return value * 2


def effect_dict(d, i):
    value = i + 1
    d[i] = value
    return value * 2


def effect_attr_read(obj, i):
    before = i + 1
    value = obj.value
    return before + value


def effect_attr_write(obj, i):
    value = i + 1
    obj.value = value
    return value * 2


effect_global = 4


def effect_global_read(i):
    before = i + 1
    return before + effect_global


def effect_global_write(i):
    global effect_global
    value = i + 1
    effect_global = value
    return value * 2


def effect_call(f, i):
    before = i + 1
    return before + f(before)


def effect_call_arg(f, x, y):
    before = x + 1
    return before + f(y)


def twice(x):
    return x * 2


overflow_call = effect_call_arg(twice, 1, 2 ** 62)


class Box:
    def __init__(self):
        self.value = 0


box = Box()
items = list(range(20))
d = {}
for i in range(100):
    index = i % 20
    assert effect_read(items, index) == index + 1 + items[index]
    assert effect_write(items, index) == (index + 1) * 2
    assert items[index] == index + 1
    assert effect_dict(d, index) == (index + 1) * 2
    assert d[index] == index + 1
    assert effect_attr_write(box, index) == (index + 1) * 2
    assert effect_attr_read(box, index) == (index + 1) * 2
    assert effect_global_write(index) == (index + 1) * 2
    assert effect_global_read(index) == (index + 1) * 2
    assert effect_call(twice, index) == (index + 1) * 3
    assert effect_call_arg(twice, index, 2) == index + 5

assert effect_call_arg(twice, 1, 2.5) == 7.0
assert effect_call_arg(twice, 1, 2 ** 62) == overflow_call
effect_global = 123
assert effect_global_read(3) == 127
del box.value
try:
    effect_attr_read(box, 3)
    assert False
except AttributeError:
    pass

events = []


class Subscript:
    def __getitem__(self, index):
        events.append(('get', index))
        return index + 10

    def __setitem__(self, index, value):
        events.append(('set', index, value))


assert effect_read(Subscript(), 3) == 17
assert effect_write(Subscript(), 3) == 8
assert events == [('get', 3), ('set', 3, 4)]
try:
    effect_read([], 3)
    assert False
except IndexError:
    pass


def fail(x):
    events.append(('call', x))
    raise ValueError('effect call')


try:
    effect_call(fail, 5)
    assert False
except ValueError as error:
    assert str(error) == 'effect call'
assert events[-1] == ('call', 6)


def effects_in_loop(values, callback):
    total = 0
    for i in range(len(values)):
        before = total + i
        values[i] = before
        total = callback(values[i]) + 1
    return total


def add_two(value):
    return value + 2


for i in range(100):
    values = [0, 0, 0, 0]
    assert effects_in_loop(values, add_two) == 18
    assert values == [0, 4, 9, 15]

events = []


def interrupt(value):
    events.append(value)
    if value == 4:
        raise ValueError('loop call')
    return value + 2


values = [0, 0, 0, 0]
try:
    effects_in_loop(values, interrupt)
    assert False
except ValueError as error:
    assert str(error) == 'loop call'
assert values == [0, 4, 0, 0]
assert events == [0, 4]
