import gc
import sys


def add(a, b):
    return a + b


def subtract(a, b):
    x = a - b
    return x


def multiply(a, b):
    return a * b


def identity(a):
    b = a
    return b


class Ops:
    def increment(self, value):
        return value + 1


def caller(a, b, obj):
    return add(a, b), subtract(a, b), multiply(a, b), obj.increment(a), identity(b)


ops = Ops()
for i in range(80):
    assert caller(i, 2, ops) == (i + 2, i - 2, i * 2, i + 1, 2)
assert caller(1.5, 2.5, ops) == (4.0, -1.0, 3.75, 2.5, 2.5)


def only_add(a, b):
    return add(a, b)


for i in range(80):
    assert only_add(i, 2) == i + 2
assert only_add('ab', 'cd') == 'abcd'


events = []


class Number:
    def __add__(self, value):
        gc.collect()
        events.append(value)
        return value + 20


assert only_add(Number(), 3) == 23
assert events == [3]

# Replacing the callable or bound method invalidates the inline guards.
original = add
add = lambda a, b: a - b
assert only_add(7, 3) == 4
add = original
assert only_add(7, 3) == 10
original_method = Ops.increment
Ops.increment = lambda self, value: value + 100
assert caller(7, 3, ops)[3] == 107
Ops.increment = original_method
ops.increment = lambda value: value - 10
assert caller(7, 3, ops)[3] == -3
del ops.increment

# Overflow uses TinyPy's ordinary integer behavior through the original call.
largest = 9223372036854775807
assert only_add(largest, 1) == largest + 1
assert caller(largest, 2, ops)[2] == largest * 2


def pass_through(value):
    return identity(value)


for i in range(80):
    assert pass_through(i) == i
value = [1, 2, 3]
assert pass_through(value) is value
assert pass_through(None) is None
assert pass_through(True) is True

# Guards run before committing the destination, including error paths.
try:
    only_add(1, [])
    assert False
except TypeError:
    pass
assert only_add(2, 3) == 5


# Inlined and ordinary leaf calls must consume the same recursion budget.
def branched_add(a, b):
    if a < 0:
        return b
    return a + b


def descend(n, leaf):
    if n == 0:
        return leaf(1, 2)
    return descend(n - 1, leaf)


for i in range(40):
    assert descend(2, add) == 3
old_limit = sys.getrecursionlimit()
sys.setrecursionlimit(40)
outcomes = []
for leaf in [add, branched_add]:
    row = []
    for n in range(50):
        try:
            assert descend(n, leaf) == 3
            row.append(True)
        except RecursionError:
            row.append(False)
    outcomes.append(row)
sys.setrecursionlimit(old_limit)
assert outcomes[0] == outcomes[1]
assert True in outcomes[0] and False in outcomes[0]


# A skipped Python frame must not skip CALL's collection safepoint. The callback
# runs after the arguments have been prepared and those arguments remain rooted.
if hasattr(gc, 'setup_debug_callback'):
    collections = 0

    def on_collection(phase, detail):
        global collections
        if phase == 'start':
            collections += 1

    def allocate_then_forward(n):
        gc.disable()
        values = [[i] for i in range(n)]
        gc.enable()
        result = identity(values)
        return result, collections

    for i in range(40):
        assert allocate_then_forward(1)[0] == [[0]]
    threshold = gc.stats()['threshold']
    gc.setup_debug_callback(on_collection)
    collections = 0
    result, observed = allocate_then_forward(threshold + 100)
    gc.setup_debug_callback(None)
    assert observed > 0
    assert len(result) == threshold + 100
    assert result[0] == [0] and result[-1] == [threshold + 99]
