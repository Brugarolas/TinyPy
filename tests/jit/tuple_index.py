import gc


def read(values, index):
    return values[index]


def consume(values):
    total = 0
    for i in range(100):
        total += values[i]
    return total


values = tuple(range(100))
for i in range(60):
    assert read(values, 2) == 2
    assert read(values, -1) == 99
    assert read(values, -100) == 0
    assert consume(values) == 4950
assert read([1, 2, 3], 1) == 2
assert read({1: 20}, 1) == 20
assert read('abc', 1) == 'b'
assert read(values, slice(1, 4, 1)) == (1, 2, 3)
for index in [-101, 100, 5000]:
    try:
        read(values, index)
        assert False
    except IndexError:
        pass
try:
    read((), 0)
    assert False
except IndexError:
    pass
try:
    read(values, 1.5)
    assert False
except TypeError:
    pass
objects = tuple([[i] for i in range(100)])
for i in range(60):
    value = read(objects, i)
    gc.collect()
    assert value == [i]

if hasattr(gc, 'setup_debug_callback'):
    original = tuple.__getitem__
    tuple.__getitem__ = lambda self, index: 123
    assert read(values, 2) == 123
    tuple.__getitem__ = original
    assert read(values, 2) == 2
