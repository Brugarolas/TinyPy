import math
import gc


def add(a, b):
    return a + b


def sub(a, b):
    return a - b


def mul(a, b):
    return a * b


def div(a, b):
    return a / b


def immediate(a):
    return (a + 3) * 2 - 1


def chain(a, b, c):
    a = a + b
    b = a * c
    a = b - a
    return a / c


for i in range(100):
    assert add(1.25, 2.5) == 3.75
    assert sub(1.25, 2.5) == -1.25
    assert mul(1.25, 2.5) == 3.125
    assert div(1.25, 2.5) == 0.5
    assert immediate(1.25) == 7.5
    assert chain(1.25, 2.5, 2.0) == 1.875

# Native entries must still accept new types via precise interpreter resumption.
assert add(1, 2) == 3 and type(add(1, 2)) is int
assert add("a", "b") == "ab"
assert immediate(2) == 9 and type(immediate(2)) is int
assert chain(1, 2, 2) == 1.5


class Number:
    def __add__(self, other):
        gc.collect()
        return other + 7

    def __truediv__(self, other):
        return other + 11


assert add(Number(), 3) == 10
assert div(Number(), 2) == 13
for zero in [0.0, -0.0, 0]:
    try:
        div(1.0, zero)
        assert False
    except ZeroDivisionError:
        pass

nan = float('nan')
inf = float('inf')
assert math.isnan(add(nan, 1.0))
assert math.isnan(mul(inf, 0.0))
assert math.isnan(div(1.0, nan))
assert div(1.0, inf) == 0.0
assert math.copysign(1.0, mul(-0.0, 2.0)) == -1.0
assert math.copysign(1.0, div(-0.0, 2.0)) == -1.0
assert math.copysign(1.0, sub(-0.0, 0.0)) == -1.0


def mixed(a, b):
    return (a + b) * b - a


def int_div(a, b):
    return a / b


for i in range(100):
    assert mixed(2.5, 3) == 14.0
    assert int_div(9, 2) == 4.5
assert mixed(2, 3) == 13 and type(mixed(2, 3)) is int
assert mixed(2.5, 3.0) == 14.0
assert int_div(9.0, 2.0) == 4.5
assert int_div(-9, 2) == -4.5
assert int_div(9007199254740992, 2) == 4503599627370496.0


# A helper between islands may clobber all scratch floating-point registers.
def helper(a):
    gc.collect()
    return a * 2.0


def across_call(a, b):
    x = a + b
    y = helper(b)
    return x * y


for i in range(100):
    assert across_call(1.25, 2.5) == 18.75


def pressure(a, b, c, d, e, f, g, h):
    x0 = a + b
    x1 = c + d
    x2 = e + f
    x3 = g + h
    x4 = a - b
    x5 = c - d
    x6 = e - f
    x7 = g - h
    return x0 * x1 + x2 * x3 + x4 * x5 + x6 * x7


for i in range(100):
    assert pressure(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0) == 188.0


# A guard after several native stores must resume with their updated values.
class Tail:
    def __rsub__(self, left):
        return left + 10


def partial(a, b, tail):
    x = a + b
    y = x * b
    return y - tail


for i in range(100):
    assert partial(1.0, 2.0, 3.0) == 3.0
assert partial(1.0, 2.0, Tail()) == 16.0
