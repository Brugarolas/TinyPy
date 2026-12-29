import gc
import math


def negate(x):
    return -x


def negate_int(x):
    return -x


def negate_float(x):
    return -x


def inplace(x):
    x = -x
    return x


def loop(x, n):
    for i in range(n):
        x = -x
    return x


def expression(x, y):
    return -(x + y) * -x


def outcome(x):
    try:
        value = negate(x)
        return type(value), value
    except TypeError as error:
        return TypeError, str(error)


# Bool must keep its own dispatch, even on runtimes where it is not an int
# subclass. Capture the cold interpreter result before compiling negate().
true_result = outcome(True)
false_result = outcome(False)


# A function containing only NEG must qualify for native compilation. Exercise
# both types at the same compiled site, including destination/source aliasing.
for i in range(100):
    assert negate(i) == 0 - i
    assert negate(1.25) == -1.25
    assert negate_int(i) == 0 - i
    assert negate_float(i * 1.0) == 0.0 - i
    assert inplace(i) == 0 - i
    assert inplace(2.5) == -2.5
    assert expression(2, 3) == 10
    assert expression(1.25, 2.5) == 4.6875
assert loop(7, 101) == -7
assert loop(1.25, 101) == -1.25
assert type(negate(3)) is int
assert type(negate(3.0)) is float
assert outcome(True) == true_result
assert outcome(False) == false_result

for value in [0.0, -0.0, float('inf'), -float('inf'), 5e-324, -5e-324]:
    expected = float.__neg__(value)
    actual = negate(value)
    assert actual == expected
    assert math.copysign(1.0, actual) == math.copysign(1.0, expected)
    assert math.copysign(1.0, inplace(value)) == math.copysign(1.0, expected)
    assert math.copysign(1.0, negate_float(value)) == math.copysign(1.0, expected)
assert math.isnan(negate(float('nan')))
assert math.isnan(negate_float(float('nan')))
assert math.copysign(1.0, negate(float('nan'))) == math.copysign(
    1.0, float.__neg__(float('nan')))
assert negate(9223372036854775807) == -9223372036854775807
# TinyPy has fixed-width ints; compare the overflow case with its own method,
# also keeping this test valid under CPython's arbitrary-precision arithmetic.
minimum = -9223372036854775807 - 1
assert negate(minimum) == int.__neg__(minimum)
assert negate_int(minimum) == int.__neg__(minimum)
assert inplace(minimum) == int.__neg__(minimum)

events = []


class Number:
    def __neg__(self):
        gc.collect()
        events.append('neg')
        return 42


class Failure:
    def __neg__(self):
        events.append('raise')
        raise ValueError('negation failed')


assert negate(Number()) == 42
assert negate_int(Number()) == 42
assert inplace(Number()) == 42
assert events == ['neg', 'neg', 'neg']
try:
    negate(Failure())
    assert False
except ValueError as error:
    assert str(error) == 'negation failed'
assert events == ['neg', 'neg', 'neg', 'raise']
for unsupported in [None, 'text', []]:
    try:
        negate(unsupported)
        assert False
    except (TypeError, AttributeError):
        pass
assert negate(8) == -8


# TinyPy allows replacing builtin magic methods. Guard both methods installed
# before compilation and mutations made by a helper in an active native frame.
if hasattr(gc, 'setup_debug_callback'):
    original_int = int.__neg__
    original_float = float.__neg__

    def patched_int(self):
        events.append('int')
        return 123

    def patched_float(self):
        events.append('float')
        return 456.5

    int.__neg__ = patched_int
    assert negate(8) == 123
    assert negate_int(8) == 123
    assert negate(1.25) == -1.25

    def compiled_with_int_patch(x):
        return -x

    for i in range(100):
        assert compiled_with_int_patch(8) == 123
        assert compiled_with_int_patch(1.25) == -1.25
    float.__neg__ = patched_float
    assert negate(1.25) == 456.5
    assert negate_float(1.25) == 456.5

    def compiled_with_both_patched(x):
        return -x

    for i in range(100):
        assert compiled_with_both_patched(8) == 123
        assert compiled_with_both_patched(1.25) == 456.5
    int.__neg__ = original_int

    def compiled_with_float_patch(x):
        return -x

    for i in range(100):
        assert compiled_with_float_patch(8) == -8
        assert compiled_with_float_patch(1.25) == 456.5
    float.__neg__ = original_float
    assert negate_int(8) == -8
    assert negate_float(1.25) == -1.25
    assert compiled_with_int_patch(8) == -8
    assert compiled_with_both_patched(1.25) == -1.25
    assert compiled_with_float_patch(1.25) == -1.25

    def mutate(change):
        if change:
            int.__neg__ = patched_int

    def across_helper(x, change):
        before = -x
        mutate(change)
        after = -x
        return before, after

    for i in range(100):
        assert across_helper(8, False) == (-8, -8)
    count = len(events)
    assert across_helper(8, True) == (-8, 123)
    assert len(events) == count + 1
    int.__neg__ = original_int
    assert across_helper(8, False) == (-8, -8)
