# `for k, v in d.items()` fuses the iterator step with the unpack (no pair
# tuple), in the interpreter (module code) and in compiled functions. Every
# other combination must keep the generic behavior.

d = {i: i * 2 for i in range(5000)}

# Module level (interpreted).
total = 0
last = None
for k, v in d.items():
    total += k + v
    last = (k, v)
assert total == 3 * sum(range(5000)) and last == (4999, 9998)

pairs = {(1, 2): 'a', (3, 4): 'b'}
keys = []
for a, b in pairs:                 # keys that are tuples: not items()
    keys.append(a + b)
assert keys == [3, 7]

try:
    for k, v in d.items():
        if k == 10:
            d[-1] = 0              # resize while iterating
    assert False
except RuntimeError:
    pass
del d[-1]

try:
    for a, b, c in {1: 2}.items():
        pass
    assert False
except ValueError:
    pass


def items_sum(m):
    s = 0
    for k, v in m.items():
        s += k * v
    return s


def keys_sum(m):
    s = 0
    for k in m:
        s += k
    return s


def values_sum(m):
    s = 0
    for v in m.values():
        s += v
    return s


def keys_of_pairs(m):
    out = 0
    for a, b in m:
        out += a * b
    return out


def maybe_mutate(m, should_mutate):
    total = 0
    for k, v in m.items():
        total += k + v
        if should_mutate and k == 3:
            m[k + 1000] = v
    return total


for _ in range(50):
    assert items_sum({1: 2, 3: 4, 5: 6}) == 2 + 12 + 30
    assert keys_sum({1: 2, 3: 4, 5: 6}) == 9
    assert values_sum({1: 2, 3: 4, 5: 6}) == 12
    assert keys_of_pairs({(1, 2): 0, (3, 4): 0}) == 14
    assert maybe_mutate({i: i for i in range(10)}, False) == 90
assert items_sum(d) == sum([i * i * 2 for i in range(5000)])
try:
    maybe_mutate({i: i for i in range(10)}, True)
    assert False
except RuntimeError:
    pass
