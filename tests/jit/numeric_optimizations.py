import math


def repeated(a, b):
    x = a * b
    y = a * b
    z = x + y
    w = x + y
    return z + w


def identities(a):
    x = a + 0
    y = x * 1
    return y - 0


def overwritten(a, b):
    x = a * b
    a = a + b
    y = a * b
    return x + y


def comparisons(a, b):
    lt = a < b
    le = a <= b
    eq = a == b
    ne = a != b
    gt = a > b
    ge = a >= b
    return [lt, le, eq, ne, gt, ge]


def branches(a, b):
    bits = 0
    if a < b:
        bits += 1
    if a <= b:
        bits += 2
    if a == b:
        bits += 4
    if a != b:
        bits += 8
    if a > b:
        bits += 16
    if a >= b:
        bits += 32
    return bits


def immediate_branches(a):
    bits = 0
    if a < 0:
        bits += 1
    if a >= 0:
        bits += 2
    if a != 0:
        bits += 4
    return bits


for i in range(100):
    assert repeated(i, 3) == i * 12
    assert identities(i) == i
    assert overwritten(i, 3) == i * 6 + 9
    assert comparisons(1.0, 2.0) == [True, True, False, True, False, False]
    assert branches(1.0, 2.0) == 11
    assert immediate_branches(-1.0) == 5

nan = float('nan')
inf = float('inf')
for a, b, expected in [(nan, 1.0, 8), (1.0, nan, 8), (nan, nan, 8),
                       (inf, inf, 38), (-inf, inf, 11), (inf, -inf, 56),
                       (-0.0, 0.0, 38), (3.0, 2, 56), (2, 3.0, 11),
                       (9007199254740993, 9007199254740992, 56),
                       ("a", "b", 11), (2, 2, 38)]:
    assert branches(a, b) == expected
    flags = comparisons(a, b)
    mask = 0
    for i in range(6):
        if flags[i]:
            mask += 1 << i
    assert mask == expected
assert immediate_branches(nan) == 4
assert immediate_branches(0.0) == 2
assert immediate_branches(-0.0) == 2
assert repeated(1.5, 2.5) == 15.0
assert overwritten(1.5, 2.5) == 13.75
assert math.copysign(1.0, identities(-0.0)) == 1.0


# Side-effecting operators must never be treated as pure common expressions.
events = []


class Number:
    def __mul__(self, other):
        events.append(other)
        return len(events)


assert repeated(Number(), 3) == 6
assert events == [3, 3]


def float_pressure(a, b, c, d, e, f):
    x0 = a * b
    x1 = c * d
    x2 = e * f
    x3 = a * c
    x4 = b * d
    x5 = a * e
    x6 = b * f
    # Keep common expressions live across register spills.
    y = a * b + c * d + e * f
    return x0 + x1 + x2 + x3 + x4 + x5 + x6 + y


for i in range(100):
    assert float_pressure(1.0, 2.0, 3.0, 4.0, 5.0, 6.0) == 116.0


def copy_paths(a, b, select):
    original = a
    if select:
        a = b
    else:
        b = a
    # Sources may be overwritten and copies may cross branch boundaries.
    x = a
    a = a + b
    y = x + original
    return a, x, y


for i in range(100):
    assert copy_paths(3, 5, True) == (10, 5, 8)
    assert copy_paths(3, 5, False) == (6, 3, 6)
assert copy_paths("a", "b", True) == ("bb", "b", "ba")


def masked_loop(value, count):
    total = 0
    for i in range(count):
        masked = value & 15
        if masked < 16 and masked >= 0:
            total += value % 1
        else:
            total += 100
    return total


for i in range(100):
    for value in [-1000, -16, -1, 0, 15, 16, 1000]:
        assert masked_loop(value, 20) == 0
assert masked_loop(7, 0) == 0


def multiply_zero_and_mod_one(value):
    return value * 0, value % 1


for i in range(100):
    assert multiply_zero_and_mod_one(i - 50) == (0, 0)


class Effects:
    def __mul__(self, value):
        events.append(("mul", value))
        return 12

    def __mod__(self, value):
        events.append(("mod", value))
        return 13


events = []
assert multiply_zero_and_mod_one(Effects()) == (12, 13)
assert events == [("mul", 0), ("mod", 1)]
