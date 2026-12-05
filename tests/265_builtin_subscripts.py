# Subscripts of exact lists, tuples and dicts run inline in the register VM
# while their canonical methods are installed. Edge cases must behave exactly
# like the methods, and replaced methods must be honored at once.

def get(c, k):
    return c[k]

def put(c, k, v):
    c[k] = v

def drop(c, k):
    del c[k]

xs = [10, 20, 30]
assert [get(xs, i) for i in (0, 2, -1, -3)] == [10, 30, 30, 10]
for bad in (3, -4):
    try:
        get(xs, bad)
        assert False
    except IndexError:
        pass
assert xs[1:] == [20, 30]
put(xs, -1, 99)
put(xs, 0, 'a')
assert xs == ['a', 20, 99]
try:
    put(xs, 5, 0)
    assert False
except IndexError:
    pass

t = (1, 2, 3)
assert get(t, -1) == 3 and get(t, 0) == 1
try:
    get(t, 3)
    assert False
except IndexError:
    pass

d = {1: 'one', 'k': 'kay'}
assert get(d, 1) == 'one' and get(d, 'k') == 'kay'
try:
    get(d, 2)
    assert False
except KeyError:
    pass
put(d, 2, 'two')
put(d, (1, 2), 'tuple key')
assert get(d, 2) == 'two' and get(d, (1, 2)) == 'tuple key'
drop(d, 1)
assert 1 not in d
try:
    drop(d, 1)
    assert False
except KeyError:
    pass

# keys with user-defined hashing go through the full protocol
class Key:
    def __init__(self, v):
        self.v = v
    def __hash__(self):
        return hash(self.v)
    def __eq__(self, other):
        return isinstance(other, Key) and other.v == self.v
    def __ne__(self, other):
        return not self.__eq__(other)

put(d, Key(5), 'five')
assert get(d, Key(5)) == 'five'
drop(d, Key(5))
assert Key(5) not in d

# subclasses keep their own methods
class Defaulting(dict):
    def __missing__(self, key):
        return 'default'

class Logged(dict):
    def __getitem__(self, k):
        return ('logged', dict.__getitem__(self, k))

assert get(Defaulting(), 'x') == 'default'
logged = Logged()
put(logged, 1, 2)
assert get(logged, 1) == ('logged', 2)

# Class.method(...) resolves through the class before its metaclass
# (`type` defines __getitem__ too, for `list[int]`)
class Doubler:
    def __getitem__(self, k):
        return k * 2

def via_class(cls, obj, k):
    return cls.__getitem__(obj, k)

assert dict.__getitem__({1: 2}, 1) == 2
assert via_class(dict, {3: 4}, 3) == 4
assert via_class(Doubler, Doubler(), 21) == 42
for _ in range(20):  # warm the method caches
    assert via_class(dict, {3: 4}, 3) == 4 and via_class(Doubler, Doubler(), 1) == 2

# replaced builtin methods (TinyPy allows it; CPython raises TypeError)
log = []
try:
    old_set, old_del = dict.__setitem__, dict.__delitem__
    dict.__setitem__ = lambda self, k, v: log.append(('set', k, v))
    dict.__delitem__ = lambda self, k: log.append(('del', k))
    patched = True
except TypeError:
    patched = False
if patched:
    e = {}
    put(e, 1, 2)
    drop(e, 1)
    dict.__setitem__, dict.__delitem__ = old_set, old_del
    assert log == [('set', 1, 2), ('del', 1)], log
    assert e == {}
    put(e, 1, 2)
    assert e == {1: 2}

print('ok')
