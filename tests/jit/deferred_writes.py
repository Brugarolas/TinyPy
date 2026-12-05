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
