"""Dict region entry guards, iterator writeback and fused unpack fallback."""


def consume(it, stop):
    total = 0
    last = -1
    for value in it:
        total += value
        last = value
        if total > stop:
            break
    return total, last


def consume_items(it, stop):
    total = 0
    last_key = -1
    last_value = -1
    for key, value in it:
        total += key + value
        last_key = key
        last_value = value
        if total > stop:
            break
    return total, last_key, last_value


def count_pairs(d):
    total = 0
    for pair in d.items():
        total += pair[0] + pair[1]
    return total


data = {i: i + 1 for i in range(3000)}
for _ in range(20):
    assert consume(iter(data), 10000000) == (4498500, 2999)
    assert consume(iter(data.values()), 10000000) == (4501500, 3000)
    assert consume_items(iter(data.items()), 10000000) == (9000000, 2999, 3000)
    assert count_pairs(data) == 9000000

# Break writes the next entry back, including when a poll has already exited.
large = {i: i + 1 for i in range(10000)}
it = iter(large)
assert consume(it, 32004000) == (32012001, 8001)
assert next(it) == 8002
it = iter(large.items())
assert consume_items(it, 64016001) == (64032004, 8001, 8002)
assert next(it) == (8002, 8003)

# A type guard exits in the middle of a hot loop. Redo exactly that entry,
# including both outputs when the second load of a fused items step exits.
mixed = {i: i + 1 for i in range(3000)}
mixed[1500] = 0.5
assert consume(iter(mixed.values()), 10000000) == (4499999.5, 3000)
assert consume_items(iter(mixed.items()), 10000000) == (8998499.5, 2999, 3000)
mixed[1500] = 'bad'
it = iter(mixed.items())
try:
    consume_items(it, 10000000)
    assert False
except TypeError:
    pass
assert next(it) == (1501, 1502)

# The same compiled unpack site can receive tuple keys/values instead of
# items. It must fall back to ordinary unpacking, including arity errors.
pairs = {(i, i + 1): (i + 2, i + 3) for i in range(100)}
assert consume_items(iter(pairs), 10000000) == (10000, 99, 100)
assert consume_items(iter(pairs.values()), 10000000) == (10400, 101, 102)
it = iter({(1, 2, 3): 0, (4, 5): 0})
try:
    consume_items(it, 10000000)
    assert False
except ValueError:
    pass
assert next(it) == (4, 5)

# Leading, interior and trailing tombstones, then an exhausted iterator.
holes = {i: i + 1 for i in range(3000)}
for i in range(3000):
    if i < 10 or i >= 2990 or i % 3 == 0:
        del holes[i]
expected_keys = list(holes)
expected_values = list(holes.values())
it = iter(holes)
assert consume(it, 10000000) == (sum(expected_keys), expected_keys[-1])
assert list(it) == []
it = iter(holes.items())
assert consume_items(it, 10000000) == (
    sum(expected_keys) + sum(expected_values), expected_keys[-1], expected_values[-1])
assert list(it) == []
assert consume(it, 10000000) == (0, -1)
assert consume_items(iter({}.items()), 10000000) == (0, -1, -1)

# Check the complete Dict backup at each entry: equal length alone misses a
# delete/insert and can leave the iterator pointing into old entry storage.
changed = {i: i for i in range(3000)}
it = iter(changed.items())
next(it)
del changed[2000]
changed[4000] = 4000
try:
    consume_items(it, 10000000)
    assert False
except RuntimeError:
    pass

# Replacing values is allowed, and a fresh region entry must see the update.
changed = {i: i for i in range(3000)}
it = iter(changed.values())
assert next(it) == 0
changed[1] = -1
assert consume(it, 10000000) == (4498498, 2999)


def mutate(d, change):
    total = 0
    for key, value in d.items():
        total += key + value
        change(d, key)
    return total


def noop(d, key):
    pass


def replace(d, key):
    if key < 2999:
        d[key + 1] = -1


def resize(d, key):
    if key == 1500:
        d.clear()


for _ in range(20):
    assert mutate(data, noop) == 9000000
try:
    mutate(data.copy(), resize)
    assert False
except RuntimeError:
    pass

# Calls are holes: values cannot be cached across a callback's mutation.
changed = {i: i for i in range(3000)}
assert mutate(changed, replace) == 4495501
assert changed[1500] == -1


class Box:
    def __init__(self, value):
        self.value = value


def carried_values(d):
    previous = Box(-1)
    total = 0
    for value in d.values():
        total += previous.value
        previous = value
    return total, previous.value


def boxed_items(d):
    total = 0
    last = None
    for key, value in d.items():
        total += value.value
        last = key
    return total, last


boxed = {'k%d' % i: Box(i) for i in range(3000)}
for _ in range(20):
    assert carried_values(boxed) == (4495500, 2999)
    assert boxed_items(boxed) == (4498500, 'k2999')
