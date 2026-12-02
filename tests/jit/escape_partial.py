import gc


class Pair:
    def __init__(self, x, y):
        self.x = x
        self.y = y


saved = None


def publish(value):
    global saved
    saved = value


def tuples(n):
    total = 0
    for i in range(n):
        p = (i, i + 1)
        alias = p
        if i % 31 == 0:
            publish(p)
            assert alias is saved
        total += alias[0] + p[-1]
    return total


def mutate(value):
    global saved
    saved = value
    value[0] = 100


def lists(n):
    total = 0
    for i in range(n):
        p = [i, 1]
        alias = p
        p[-1] = 2
        if i % 31 == 0:
            mutate(p)
            assert alias is saved
        alias[1] = 3
        total += p[0] + alias[1]
    return total


def objects(n):
    global saved
    total = 0
    for i in range(n):
        p = Pair(i, 2)
        alias = p
        p.y = 3
        if i % 31 == 0:
            saved = p
            saved.x = 100
            assert saved is alias
        total += alias.x + p.y
    return total


def returning(i, escape):
    p = [i, i + 1]
    p[1] = i + 2
    if escape:
        return p
    return p[0] + p[1]


for _ in range(3):
    assert tuples(400) == 160000
    expected = sum([(100 if i % 31 == 0 else i) + 3 for i in range(400)])
    assert lists(400) == expected
    assert objects(400) == expected
for i in range(200):
    assert returning(i, False) == 2 * i + 2
    assert returning(i, True) == [i, i + 2]


# Two simultaneously virtual objects: materializing one must preserve the other.
# On the escaping path, a virtual child stored into its virtual parent must be
# real before the parent's save slot receives it.
def nested(n):
    total = 0
    for i in range(n):
        child = [i, 2]
        parent = [0, 3]
        child[1] = 4
        if i % 31 == 0:
            parent[0] = child
            publish(parent)
            assert saved[0] is child
            child[1] = 5
            assert saved[0][1] == 5
        else:
            parent[0] = i
            total += parent[0]
        total += child[1]
    return total


assert nested(400) == sum([(5 if i % 31 == 0 else i + 4) for i in range(400)])


# Dynamic indices, bounds failures, and self-reference require real lists.
def indexed(i, index):
    p = [i, 2]
    p[0] = i + 1
    if index != 0:
        p[index] = 7
    return p[0] + p[1]


for i in range(100):
    assert indexed(i, 0) == i + 3
assert indexed(4, -1) == 12
try:
    indexed(4, 2)
    assert False
except IndexError:
    pass
assert indexed(4, 0) == 7


def self_reference(i, escape):
    p = [i, 2]
    if escape:
        p[0] = p
        return p
    return p[0]


for i in range(100):
    assert self_reference(i, False) == i
cycle = self_reference(3, True)
assert cycle[0] is cycle


# Components installed by SROA must remain GC roots, including at a join with
# a materialized path. Also cover forced frame materialization via locals().
def roots(n):
    total = 0
    for i in range(n):
        p = [None, i]
        p[0] = Pair(i, i + 1)
        if i % 7 == 0:
            publish(p)
        if i % 11 == 0:
            snapshot = locals()
            assert snapshot['p'][1] == i
        gc.collect()
        total += p[0].x + p[1]
    return total


assert roots(100) == 9900


# A setter replaced after compilation must execute exactly once per assignment.
if hasattr(gc, 'setup_debug_callback'):
    original = list.__setitem__
    events = []

    def setter(self, index, value):
        events.append(index)
        original(self, index, value + 10)

    def update(i):
        p = [i, 2]
        p[0] = i + 1
        return p[0]

    for i in range(100):
        assert update(i) == i + 1
    list.__setitem__ = setter
    assert update(3) == 14
    list.__setitem__ = original
    assert events == [0]
    assert update(3) == 4

    # Reads and len() must honor changes both after and before compilation.
    def read_list(i):
        p = [i, 2]
        return p[0] + len(p)

    def read_tuple(i):
        p = (i, 2)
        return p[0] + len(p)

    for i in range(100):
        assert read_list(i) == i + 2
        assert read_tuple(i) == i + 2
    list_get = list.__getitem__
    tuple_get = tuple.__getitem__
    list_len = list.__len__
    tuple_len = tuple.__len__
    list.__getitem__ = lambda self, index: 40
    tuple.__getitem__ = lambda self, index: 50
    assert read_list(3) == 42
    assert read_tuple(3) == 52
    list.__len__ = lambda self: 7
    tuple.__len__ = lambda self: 9
    assert read_list(3) == 47
    assert read_tuple(3) == 59

    def compiled_while_changed(i):
        a = [i, 2]
        b = (i, 3)
        return a[0] + b[0] + len(a) + len(b)

    for i in range(100):
        assert compiled_while_changed(i) == 106
    list.__getitem__ = list_get
    tuple.__getitem__ = tuple_get
    list.__len__ = list_len
    tuple.__len__ = tuple_len
    assert read_list(3) == 5
    assert read_tuple(3) == 5
    assert compiled_while_changed(3) == 10
