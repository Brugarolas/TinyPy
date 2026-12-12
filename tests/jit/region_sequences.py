"""Lists and tuples in native regions: virtual builds, partial escapes, and
loops stepping list/tuple iterators in registers."""

saved = None


def partial(n):
    global saved
    total = 0
    for i in range(n):
        p = (i, i + 1)
        if i & 255 == 0:
            saved = p
        total += p[0] + p[1]
    return total, p


for _ in range(10):
    total, last = partial(2000)
    assert total == 2000 * 2000 and last == (1999, 2000)
    assert saved == (1792, 1793)


# The object saved on the cold path is the same one the loop variable holds.
def identity(n):
    global saved
    p = None
    for i in range(n):
        p = [i, -i]
        if i == n - 1:
            saved = p
    return p


for _ in range(10):
    last = identity(1000)
    assert last is saved and last == [999, -999]


def stores(n):
    total = 0
    for i in range(n):
        p = [i, 1, 2]
        p[0] = i + 2
        p[-1] = 7
        total += p[0] + p[1] + p[2]
    return total, p


for _ in range(10):
    assert stores(1000) == (sum(range(1000)) + 1000 * 10, [1001, 1, 7])


# A read at a variable index builds the list for real.
def variable(n):
    total = 0
    for i in range(n):
        p = [i, 2 * i, 3 * i]
        total += p[i % 3]
    return total


expected_variable = sum([[i, 2 * i, 3 * i][i % 3] for i in range(999)])
for _ in range(10):
    assert variable(999) == expected_variable

# A replaced __setitem__ (TinyPy allows patching builtins; CPython does not).
list_set = list.__setitem__
try:
    list.__setitem__ = lambda self, index, value: None
    patched = True
except TypeError:
    patched = False
if patched:
    assert stores(10) == (sum(range(10)) + 10 * 3, [9, 1, 2])
    list.__setitem__ = list_set
    assert stores(10) == (sum(range(10)) + 10 * 10, [11, 1, 7])


# Loops over lists and tuples step their iterators in registers.
def total(values):
    result = 0
    for x in values:
        result += x
    return result


def total_float(values):
    result = 0.0
    for x in values:
        result += x * 0.5
    return result


def first_above(values, limit):
    for x in values:
        if x > limit:
            break
    return x


def resume(values, stop):
    it = iter(values)
    for x in it:
        if x == stop:
            break
    return list(it)


class Item:
    def __init__(self, v):
        self.v = v


def fields(items):
    result = 0
    for item in items:
        result += item.v
    return result


numbers = list(range(5000))
frozen = tuple(numbers)
halves = [i * 0.5 for i in range(1000)]
items = [Item(i) for i in range(1000)]
for _ in range(20):
    assert total(numbers) == sum(numbers)
    assert total(frozen) == sum(numbers)
    assert total_float(halves) == sum(halves) * 0.5
    assert first_above(numbers, 4000) == 4001
    assert first_above(frozen, 10) == 11
    assert resume(numbers, 4990) == list(range(4991, 5000))
    assert resume(frozen, 4997) == [4998, 4999]
    assert fields(items) == sum(range(1000))

assert total([]) == 0 and total(()) == 0
assert total([1, 2.5, 3]) == 6.5
assert total_float([1, 2, 3.0]) == 3.0
mixed = numbers[:100] + ['a']
try:
    total(mixed)
    assert False
except TypeError:
    pass


# A list growing inside the loop (a hole) still ends where the interpreter does.
def grow(n):
    seq = [0, 1]
    count = 0
    for x in seq:
        if len(seq) < n:
            seq.append(x + 2)
        count += 1
    return count, seq[-1]


for _ in range(10):
    assert grow(500) == (500, 499)
