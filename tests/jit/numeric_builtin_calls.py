"""Direct numeric builtin calls and fallback after a site has become hot."""


def minimum(a, b, n=100):
    result = None
    for _ in range(n):
        result = min(a, b)
    return result


def maximum(a, b, n=100):
    result = None
    for _ in range(n):
        result = max(a, b)
    return result


def magnitude(a, n=100):
    result = None
    for _ in range(n):
        result = abs(a)
    return result


for _ in range(20):
    assert minimum(3, -5) == -5
    assert maximum(-5, 3) == 3
    assert magnitude(-8) == 8

# Both exact numeric paths, ties, NaNs, signed zeros and integer limits.
low = -9223372036854775807 - 1
high = 9223372036854775807
assert minimum(low, high) == low
assert maximum(low, high) == high
assert magnitude(low) == abs(low)  # preserves the engine's overflow semantics
assert minimum(3.5, -2.5) == -2.5
assert maximum(3.5, -2.5) == 3.5
assert magnitude(-2.5) == 2.5
assert repr(minimum(-0.0, 0.0)) == repr(-0.0)
assert repr(maximum(0.0, -0.0)) == repr(0.0)
assert repr(magnitude(-0.0)) == repr(0.0)
nan = float('nan')
assert minimum(nan, 1.0) != minimum(nan, 1.0)
assert maximum(nan, 1.0) != maximum(nan, 1.0)
assert minimum(1.0, nan) == 1.0
assert maximum(1.0, nan) == 1.0
assert magnitude(nan) != magnitude(nan)
assert minimum(float('-inf'), float('inf')) == float('-inf')
assert magnitude(float('-inf')) == float('inf')

# Mixed types and bools go through normal comparison and retain the winner.
assert type(minimum(1.0, 1)) is float
assert type(maximum(1, 1.0)) is int
try:
    expected_bool = min(True, 2)
    comparable_bool = True
except TypeError:  # TinyPy does not order bools and ints.
    comparable_bool = False
if comparable_bool:
    assert minimum(True, 2) is expected_bool
else:
    try:
        minimum(True, 2)
        assert False
    except TypeError:
        pass
assert minimum('z', 'a') == 'a'
assert maximum('z', 'a') == 'z'


class Number:
    def __init__(self, value):
        self.value = value

    def __lt__(self, other):
        return self.value < other.value

    def __gt__(self, other):
        return self.value > other.value

    def __abs__(self):
        return self.value + 100


a, b = Number(2), Number(9)
assert minimum(a, b) is a
assert maximum(a, b) is b
assert magnitude(a) == 102
try:
    minimum(1, 'x')
    assert False
except TypeError:
    pass
try:
    magnitude('x')
    assert False
except (TypeError, AttributeError):
    pass

# Replacing the callable at a compiled site must take effect immediately.
original_min, original_max, original_abs = min, max, abs
min = lambda a, b: b + 100
max = lambda a, b: a - 100
abs = lambda a: a - 1
assert minimum(2, 9) == 109
assert maximum(2, 9) == -98
assert magnitude(-2) == -3
min, max, abs = original_min, original_max, original_abs
assert minimum(2, 9) == 2
assert maximum(2, 9) == 9
assert magnitude(-2) == 2

# Native abs checks the numeric method version too (TinyPy permits patches).
old_abs = int.__abs__
try:
    int.__abs__ = lambda self: 123
    patched = True
except TypeError:
    patched = False
if patched:
    assert magnitude(-2) == 123
    int.__abs__ = old_abs
    assert magnitude(-2) == 2

# General signatures must still perform binding and call key in argument order.
seen = []


def key(value):
    seen.append(value)
    return -value


assert min(3, 5, key=key) == 5
assert seen == [3, 5]
assert max([3, 5]) == 5
assert min(9, 8, 7) == 7
assert max(9, 8, 7) == 9
try:
    min()
    assert False
except TypeError:
    pass


# An alias can change target in a hot loop. Arguments must not be overwritten
# before fallback, and comparisons with side effects must run exactly once.
def alternating(n):
    total = 0
    fn = original_min
    for i in range(n):
        total += fn(i, i + 1)
        if i == 150:
            fn = original_max
    return total


assert alternating(300) == sum(range(300)) + 149


class Counted:
    def __lt__(self, other):
        seen.append(1)
        return False


seen.clear()
first, second = Counted(), Counted()
assert minimum(first, second, 17) is first
assert len(seen) == 17


# An inner loop can compile its caller before a later call IC is warm. The
# native call must still populate that IC, permitting later guarded inlining.
def small_sum(items):
    total = 0
    for item in items:
        total += item
    return total


def cold_calls(fn, items, n):
    total = 0
    for _ in range(n):
        for i in range(8):
            total += i
        total += fn(items)
    return total


items = list(range(8))
for _ in range(20):
    assert small_sum(items) == 28
assert cold_calls(small_sum, items, 300) == 56 * 300
assert cold_calls(lambda items: -1, items, 300) == 27 * 300
assert cold_calls(small_sum, [1.5, 2.5], 300) == 32 * 300
assert cold_calls(small_sum, [], 300) == 28 * 300


class Callable:
    def __call__(self, items):
        return 2


assert cold_calls(Callable(), items, 300) == 30 * 300
try:
    cold_calls(small_sum, ['bad'], 300)
    assert False
except TypeError:
    pass
