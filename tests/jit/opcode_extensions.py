import gc


def invert(x):
    return ~x


def invert_expression(x):
    a = ~x
    return ~a + a


def invert_loop(x, n):
    for i in range(n):
        x = ~x
    return x


def invert_after_write(x, y):
    before = x + 1
    return before, ~y


def not_int(x):
    return not x


def not_float(x):
    return not x


def not_after_write(x, y):
    before = x + 1
    return before, not y


def identical_int(a, b):
    return a is b


def different_int(a, b):
    return a is not b


def identical_float(a, b):
    return a is b


def different_float(a, b):
    return a is not b


def identity_transition(use_int):
    x = 1 if use_int else 1.0
    return x is 1.0


def power(x, y):
    return x ** y


def unpack(x):
    a, b, c = x
    return a, b, c


def unpack_star(x):
    a, *rest = x
    return a, rest


nan = float('nan')
nan_identical = identical_float(nan, nan)
nan_different = different_float(nan, nan)
signed_zero_identical = identical_float(-0.0, 0.0)
mixed_identical = identical_int(1, True)
mixed_float = identical_float(1, 1.0)
transition_int = identity_transition(True)
for i in range(100):
    assert invert(i) == -i - 1
    assert invert_expression(i) == -1
    assert invert_loop(i, 3) == -i - 1
    assert invert_after_write(i, i) == (i + 1, -i - 1)
    assert not_int(i) == (i == 0)
    assert not_float(i * 1.0) == (i == 0)
    assert not_after_write(i, i) == (i + 1, i == 0)
    assert identical_int(i, i)
    assert not different_int(i, i)
    assert identical_float(1.25, 1.25)
    assert not different_float(1.25, 1.25)
    assert identity_transition(False)
    assert power(3, 5) == 243
    assert power(4.0, 0.5) == 2.0
    assert unpack([1, 2, 3]) == (1, 2, 3)
    assert unpack((4, 5, 6)) == (4, 5, 6)
    assert unpack_star([1, 2, 3]) == (1, [2, 3])
    assert unpack_star((1,)) == (1, [])

assert invert(-9223372036854775807 - 1) == 9223372036854775807
assert invert(9223372036854775807) == -9223372036854775807 - 1
assert invert_loop(-9223372036854775807 - 1, 2) == -9223372036854775807 - 1
assert not_float(-0.0) is True
assert not_float(float('nan')) is False
assert identical_float(nan, nan) == nan_identical
assert different_float(nan, nan) == nan_different
assert identical_float(-0.0, 0.0) == signed_zero_identical
assert identical_int(1, True) == mixed_identical
assert identical_float(1, 1.0) == mixed_float
assert identity_transition(True) == transition_int
assert power(2, -3) == 0.125
assert power(0, 0) == 1

events = []


class Number:
    def __invert__(self):
        gc.collect()
        events.append('invert')
        return 17

    def __bool__(self):
        events.append('bool')
        return False

    def __pow__(self, other):
        gc.collect()
        events.append('pow')
        return other + 100

    def __rpow__(self, other):
        events.append('rpow')
        return other + 200


assert invert(Number()) == 17
assert invert_after_write(8, Number()) == (9, 17)
assert invert_loop(Number(), 1) == 17
assert not_after_write(8, Number()) == (9, True)
assert power(Number(), 3) == 103
assert power(3, Number()) == 203
assert events == ['invert', 'invert', 'invert', 'bool', 'pow', 'rpow']


class Failure:
    def __invert__(self):
        raise ValueError('invert failed')

    def __pow__(self, other):
        raise ValueError('power failed')


for f, args in [(invert, (Failure(),)), (power, (Failure(), 2)),
                (unpack, ([1, 2],)), (unpack, ([1, 2, 3, 4],)),
                (unpack_star, ([],))]:
    try:
        f(*args)
        assert False
    except ValueError:
        pass

for f, args in [(invert, (1.0,)), (unpack, (123,)), (unpack_star, (123,))]:
    try:
        f(*args)
        assert False
    except (TypeError, AttributeError):
        pass

# Destinations remain rooted across a later call/collection, and starred
# unpack creates a fresh list on every invocation.
objects = [Number(), Number(), Number()]
a, b, c = unpack(objects)
gc.collect()
assert a is objects[0] and b is objects[1] and c is objects[2]
first = unpack_star(objects)[1]
second = unpack_star(objects)[1]
first.append(42)
assert len(second) == 2

