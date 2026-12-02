import gc

events = []


class Key:
    def __init__(self, value):
        self.value = value

    def __hash__(self):
        return self.value

    def __eq__(self, other):
        gc.collect()
        events.append(other)
        return other == self.value

    def __ne__(self, other):
        return not self == other


class BadHash:
    def __hash__(self):
        raise ValueError('hash')

    def __eq__(self, other):
        return False

    def __ne__(self, other):
        return True


class Container:
    def __getitem__(self, key):
        return key + 100

    def __contains__(self, key):
        return key == 3


def read(d, key):
    return d[key]


def contains(d, key):
    return key in d, key not in d


def check(d, keys):
    total = 0
    for key in keys:
        if key in d:
            total += d[key]
    return total


for i in range(60):
    assert read({1: 20}, 1) == 20
    assert contains({1: 20}, 1) == (True, False)
    assert contains({1: 20}, 2) == (False, True)
    assert check({i: i for i in range(40)}, list(range(50))) == 780

# Tombstones, large indices and rehashing cannot leave a cached entry pointer.
d = {i: i for i in range(70000)}
for i in range(0, 70000, 3):
    del d[i]
for i in range(60):
    assert read(d, 1000) == 1000
    assert contains(d, 999) == (False, True)
    d[1000] = 1001
    assert read(d, 1000) == 1001
    d[1000] = 1000

# Small inline strings, heap strings and equal but distinct strings.
for key in ['', 'short', 'long-dictionary-key-with-unicode-ñ']:
    d = {key: [23]}
    for i in range(40):
        assert read(d, ('!' + key)[1:]) == [23]
        assert contains(d, key) == (True, False)

# A primitive query may collide with a stored key requiring arbitrary Python.
d = {Key(7): [42]}
events.clear()
assert read(d, 7) == [42]
assert events == [7]
events.clear()
assert contains(d, 7) == (True, False)
assert events == [7, 7]
assert read({True: 8}, 1) == 8
assert read({0.0: 9}, 0) == 9
assert read({1: 10}, True) == 10
assert read({0: 11}, 0.0) == 11

assert read(Container(), 3) == 103
assert contains(Container(), 3) == (True, False)
assert contains([1, 2, 3], 3) == (True, False)
for key in [[], BadHash()]:
    try:
        read({}, key)
        assert False
    except (TypeError, ValueError):
        pass
try:
    read({}, 'absent')
    assert False
except KeyError:
    pass
assert read({1: 20}, 1) == 20

# TinyPy permits patching builtin type methods; CPython does not.
if hasattr(gc, 'setup_debug_callback'):
    old_get = dict.__getitem__
    old_contains = dict.__contains__
    dict.__getitem__ = lambda self, key: 77
    dict.__contains__ = lambda self, key: False
    assert read({1: 20}, 1) == 77
    assert contains({1: 20}, 1) == (False, True)
    dict.__getitem__ = old_get
    dict.__contains__ = old_contains
    assert read({1: 20}, 1) == 20
    assert contains({1: 20}, 1) == (True, False)
