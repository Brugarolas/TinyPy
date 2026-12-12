import gc
import math


def floor(a, b):
    return a // b


def mod(a, b):
    return a % b


def mixed_left(a, b):
    return a // b, a % b


def mixed_right(a, b):
    return a // b, a % b


def hot_loop(a, b):
    total = 0.0
    for i in range(40):
        x = a + i * 0.25
        total += x // b
        total += x % b
    return total


for i in range(100):
    assert floor(7.5, 2.0) == 3.0
    assert mod(7.5, 2.0) == 1.5
    assert mixed_left(7, 2.5) == (2.0, 2.0)
    assert mixed_right(7.5, 2) == (3.0, 1.5)

for a, b in [(7.5, 2.0), (-7.5, 2.0), (7.5, -2.0)]:
    expected = 0.0
    for i in range(40):
        x = a + i * 0.25
        expected += x // b
        expected += x % b
    for _ in range(20):
        assert hot_loop(a, b) == expected


def same(actual, expected):
    assert type(actual) is type(expected)
    if math.isnan(expected):
        assert math.isnan(actual)
    else:
        assert actual == expected
        if actual == 0.0:
            assert math.copysign(1.0, actual) == math.copysign(1.0, expected)


# divmod shares the language semantics but does not execute these JIT opcodes.
values = [0.0, -0.0, 1.0, -1.0, 7.5, -7.5, 1e30, -1e30,
          5e-324, -5e-324, float('inf'), -float('inf'), float('nan')]
for a in values:
    for b in [0.1, -0.1, 2.0, -2.0, 1e30, -1e30,
              float('inf'), -float('inf'), float('nan')]:
        q, r = divmod(a, b)
        same(floor(a, b), q)
        same(mod(a, b), r)

for a, b in [(9007199254740993, 3.5), (-9007199254740993, -3.5),
             (9, -2.5), (9.5, -2), (-9.5, 2)]:
    q, r = divmod(float(a), float(b))
    left = mixed_left(a, b)
    right = mixed_right(a, b)
    same(left[0], q)
    same(left[1], r)
    same(right[0], q)
    same(right[1], r)

# The result register may alias an operand (x //= b): an int operand turns
# into a float result, which must not confuse the type profile.
def aliased(n, b):
    x = n
    y = n
    for i in range(30):
        x //= b
        y %= b
        x = x + n
        y = y + n
    return x, y


for i in range(20):
    assert aliased(1000, 2.5) == aliased(1000.0, 2.5)
    assert aliased(-7, 0.75) == aliased(-7.0, 0.75)
assert type(aliased(1000, 3)[0]) is int

# Changed input types must keep integer result types and reflected dispatch.
assert floor(7, 2) == 3 and type(floor(7, 2)) is int
assert mod(7, 2) == 1 and type(mod(7, 2)) is int
assert mod('%s!', 'yes') == 'yes!'
for f in [floor, mod]:
    for zero in [0.0, -0.0, 0]:
        try:
            f(7.5, zero)
            assert False
        except ZeroDivisionError:
            pass
try:
    hot_loop(7.5, 0.0)
    assert False
except ZeroDivisionError:
    pass


class Number:
    def __floordiv__(self, other):
        gc.collect()
        return 123

    def __rfloordiv__(self, other):
        return 456

    def __mod__(self, other):
        gc.collect()
        return 789

    def __rmod__(self, other):
        return 987


assert floor(Number(), 2.0) == 123
assert floor(2.0, Number()) == 456
assert mod(Number(), 2.0) == 789
assert mod(2.0, Number()) == 987

if hasattr(gc, 'setup_debug_callback'):
    old_floor = float.__floordiv__
    old_mod = float.__mod__
    old_reflected = float.__rfloordiv__
    old_int = int.__floordiv__

    def patched(self, other):
        return 1234.5

    def change(flag):
        if flag:
            float.__floordiv__ = patched
            float.__mod__ = patched

    def across_call(a, b, flag):
        before = a // b
        change(flag)
        return before, a // b, a % b

    for i in range(100):
        assert across_call(7.5, 2.0, False) == (3.0, 3.0, 1.5)
    assert across_call(7.5, 2.0, True) == (3.0, 1234.5, 1234.5)
    assert floor(7.5, 2.0) == 1234.5
    assert mod(7.5, 2.0) == 1234.5

    def compiled_patched(a, b):
        return a // b, a % b

    for i in range(100):
        assert compiled_patched(7.5, 2.0) == (1234.5, 1234.5)
    float.__floordiv__ = old_floor
    float.__mod__ = old_mod
    assert compiled_patched(7.5, 2.0) == (3.0, 1.5)
    float.__rfloordiv__ = patched
    assert mixed_left(7, 2.5)[0] == 1234.5
    float.__rfloordiv__ = old_reflected
    int.__floordiv__ = patched
    assert mixed_left(7, 2.5)[0] == 1234.5
    int.__floordiv__ = old_int

