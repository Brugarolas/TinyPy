"""Dict lookups inside native regions (DICT_FIND + ITEM_LOAD on the entry).

`key in d` and `d[key]` probe once; absent keys, user keys, subclasses and
patched dict methods all resume the interpreter, which does the real thing.
"""

ints = {i: i * 2 for i in range(256)}


def scan(d, n):
    result = 0
    for i in range(n):
        key = i & 255
        if key in d:
            result += d[key]
    return result


def misses(d, n):
    count = 0
    for i in range(n):
        if (i & 511) not in d:
            count += 1
    return count


def strict(d, n):
    total = 0
    for i in range(n):
        total += d[i & 255]
    return total


def floats(d, n):
    total = 0.0
    for i in range(n):
        total += d[i & 7] * 0.5
    return total


for _ in range(20):
    assert scan(ints, 2560) == 10 * sum(range(256)) * 2
    assert misses(ints, 2048) == 1024
    assert strict(ints, 2560) == 10 * sum(range(256)) * 2
    assert floats({i: i * 1.5 for i in range(8)}, 800) == 100 * sum([i * 1.5 for i in range(8)]) * 0.5

# An absent key on the strict path: KeyError from the interpreter.
partial = {i: 1 for i in range(200)}
try:
    strict(partial, 300)
    assert False
except KeyError:
    pass


# A subclass with __missing__ is not an exact dict.
class Defaulted(dict):
    def __missing__(self, key):
        return 7


assert strict(Defaulted(list(partial.items())), 256) == 200 + 56 * 7

# Equal keys of another type: 1.0 finds 1 (equal numbers hash alike).
assert hash(1.0) == hash(1) and hash(-0.0) == hash(0) and hash(-3.0) == hash(-3)
assert 1 in {1.0: 5} and 1.0 in {1: 5} and {2: 'x'}[2.0] == 'x'
assert scan({1.0: 5, 2: 6}, 3) == 5 + 6


# User keys whose __eq__ the probe would have to call.
class Key:
    def __init__(self, v):
        self.v = v

    def __hash__(self):
        return self.v

    def __eq__(self, other):
        return other == self.v

    def __ne__(self, other):
        return not self.__eq__(other)


odd = {Key(i): i for i in range(4)}
assert scan(odd, 4) == 0 + 1 + 2 + 3


# str keys and object values (copied into the register).
class Box:
    def __init__(self, v):
        self.v = v


names = {'k%d' % i: Box(i) for i in range(16)}
keys = ['k%d' % (i & 15) for i in range(64)]


def boxes(d, ks):
    total = 0
    for k in ks:
        if k in d:
            total += d[k].v
    return total


for _ in range(20):
    assert boxes(names, keys) == 4 * sum(range(16))
assert boxes(names, ['k1', 'zz', 'k2']) == 3


# A global dict, and a key deleted in a hole mid-loop.
table = {i: i for i in range(64)}


def drop(i):
    if i == 100:
        del table[5]
    return [i]


def global_scan(n):
    total = 0
    for i in range(n):
        drop(i)
        key = i & 63
        if key in table:
            total += table[key]
    return total


expected = sum([i & 63 for i in range(300)]) - 5 * len([i for i in range(101, 300) if i & 63 == 5])
assert global_scan(300) == expected

# Iteration: keys, values and items step the dict iterator in registers.
def sum_keys(d):
    total = 0
    for k in d:
        total += k
    return total


def sum_values(d):
    total = 0
    for v in d.values():
        total += v
    return total


def sum_items(d):
    total = 0
    for k, v in d.items():
        total += k * v
    return total


def first_key_above(d, limit):
    for k in d:
        if k > limit:
            break
    return k


def fields_of(d):
    total = 0
    for v in d.values():
        total += v.v
    return total


big = {i: i + 1 for i in range(3000)}
holes = {i: 1 for i in range(3000)}
for i in range(0, 3000, 3):
    del holes[i]
boxed = {i: Box(i) for i in range(500)}
for _ in range(20):
    assert sum_keys(big) == sum(range(3000))
    assert sum_values(big) == sum(range(1, 3001))
    assert sum_items(big) == sum([i * (i + 1) for i in range(3000)])
    assert sum_keys(holes) == sum([i for i in range(3000) if i % 3])
    assert sum_values(holes) == 2000
    assert first_key_above(big, 2500) == 2501
    assert fields_of(boxed) == sum(range(500))
assert sum_keys({}) == 0 and sum_items({}) == 0
assert sum_values({1: 2.5, 2: 3}) == 5.5

# Resuming an iterator the loop broke out of.
it = iter(big)
for k in it:
    if k == 2990:
        break
assert list(it) == list(range(2991, 3000))


# The dict changing during iteration: RuntimeError, as in the interpreter.
def grow_while_iterating(d):
    count = 0
    for k in d:
        if count == 10:
            d[-1] = 0
        count += 1
    return count


try:
    grow_while_iterating({i: i for i in range(100)})
    assert False
except RuntimeError:
    pass
it = iter(big)
next(it)
big[-5] = 1
try:
    sum_keys_rest = 0
    for k in it:
        sum_keys_rest += k
    assert False
except RuntimeError:
    pass
del big[-5]
named = {'a%d' % i: i for i in range(100)}
assert sum([v for k, v in named.items()]) == sum(range(100))


# Patched dict methods (TinyPy allows it; CPython refuses).
get = dict.__getitem__
try:
    dict.__getitem__ = lambda self, key: 1
    patched = True
except TypeError:
    patched = False
if patched:
    assert strict(ints, 10) == 10
    dict.__getitem__ = get
    assert strict(ints, 10) == sum(range(10)) * 2
contains = dict.__contains__
try:
    dict.__contains__ = lambda self, key: False
    patched = True
except TypeError:
    patched = False
if patched:
    assert misses(ints, 10) == 10
    dict.__contains__ = contains
    assert misses(ints, 10) == 0
