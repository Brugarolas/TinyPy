"""Native dict mutations, tombstone cleanup and effect-free fallback."""
import gc


def put(d, key, value):
    d[key] = value


def drop(d, key):
    del d[key]


for i in range(80):
    d = {}
    put(d, i, i + 1)
    put(d, i, i + 2)
    assert d[i] == i + 2
    drop(d, i)
    assert d == {}

# Grow through both index widths, compact and reinsert in a different order.
for size in [1, 16, 300, 20000]:
    d = {}
    for i in range(size):
        put(d, i, i + 1)
    for i in range(0, size, 2):
        drop(d, i)
    for i in range(0, size, 2):
        put(d, i, -i)
    expected = list(range(1, size, 2)) + list(range(0, size, 2))
    assert list(d) == expected
    for i in expected:
        assert d[i] == (i + 1 if i % 2 else -i)
        drop(d, i)
    assert len(d) == 0
    # Reuse a large, empty table for a small workload.
    for i in range(100):
        put(d, i, [i])
        assert d[i] == [i]
        drop(d, i)

# Random churn compared with an independent ordered list model.
d, order, values = {}, [], {}
state = 7
for i in range(3000):
    state = (state * 1664525 + 1013904223) & 65535
    key = state % 97
    if state & 128:
        put(d, key, i)
        if key not in order:
            order.append(key)
        values[key] = i
    elif key in order:
        drop(d, key)
        order.remove(key)
        del values[key]
    assert list(d) == order
    assert list(d.values()) == [values[k] for k in order]

# A cluster wrapping around the end of the index array. Removing its tail
# must clear only tombstones, leaving all live entries and their order intact.
class Collision:
    def __init__(self, value):
        self.value = value

    def __hash__(self):
        return 15

    def __eq__(self, other):
        return isinstance(other, Collision) and self.value == other.value

    def __ne__(self, other):
        return not self == other


keys = [Collision(i) for i in range(80)]
for reverse in [False, True]:
    d = {k: k.value for k in keys}
    removed = keys[::2]
    if reverse:
        removed = removed[::-1]
    for k in removed:
        drop(d, k)
        for live in keys[1::2]:
            assert d[live] == live.value
    for k in removed:
        put(d, k, k.value)
    assert list(d) == keys[1::2] + removed

# Primitive probes colliding with user keys must fall back before any effect.
events = []


class UserKey:
    def __hash__(self):
        return 7

    def __eq__(self, other):
        gc.collect()
        events.append(other)
        return other == 7

    def __ne__(self, other):
        return not self == other


stored = UserKey()
d = {stored: 1}
put(d, 7, 42)
assert events == [7]
assert list(d.keys())[0] is stored
assert list(d.values()) == [42]
events.clear()
drop(d, 7)
assert events == [7] and len(d) == 0

for stored, query in [(True, 1), (0.0, 0), (1, True), (0, 0.0)]:
    d = {stored: 1}
    put(d, query, 2)
    assert len(d) == 1 and d[stored] == 2
    drop(d, query)
    assert len(d) == 0

class BadHash:
    def __hash__(self):
        raise ValueError('hash')

    def __eq__(self, other):
        return False

    def __ne__(self, other):
        return True


for key in [[], BadHash()]:
    d = {}
    try:
        put(d, key, 1)
        assert False
    except (TypeError, ValueError):
        pass
    try:
        drop(d, key)
        assert False
    except (TypeError, ValueError):
        pass
    assert d == {}
try:
    drop({}, 'absent')
    assert False
except KeyError:
    pass

# String keys and heap values keep the generational write barrier.
d = {}
gc.collect()
for i in range(100):
    put(d, 'heap-key-' + str(i), [i, {'value': i}])
if hasattr(gc, 'collect_minor'):
    gc.collect_minor()
else:
    gc.collect()
for i in range(100):
    key = 'heap-key-' + str(i)
    assert d[key] == [i, {'value': i}]
    drop(d, key)
assert d == {}

# Subclasses and patched builtin methods retain ordinary dispatch.
class Logged(dict):
    def __setitem__(self, key, value):
        events.append(('set', key, value))

    def __delitem__(self, key):
        events.append(('del', key))


events.clear()
put(Logged(), 2, 3)
drop(Logged(), 2)
assert events == [('set', 2, 3), ('del', 2)]
if hasattr(gc, 'setup_debug_callback'):
    old_set, old_del = dict.__setitem__, dict.__delitem__
    dict.__setitem__ = lambda self, k, v: events.append(('set', k, v))
    dict.__delitem__ = lambda self, k: events.append(('del', k))
    events.clear()
    d = {}
    put(d, 4, 5)
    drop(d, 4)
    dict.__setitem__, dict.__delitem__ = old_set, old_del
    assert events == [('set', 4, 5), ('del', 4)] and d == {}
    put(d, 4, 5)
    assert d == {4: 5}
    drop(d, 4)
    assert d == {}
