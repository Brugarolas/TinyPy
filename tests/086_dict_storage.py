# The storage of a dict by the keys it has held at once (PyDict.c): nothing
# while it is empty, one entry and a shared read-only index for one key, one
# block with an index and four entries for two to four, an index and an
# entries buffer of their own beyond that. Sets are the same payload. Every
# step between those shapes must behave like any other dict, in the
# interpreter and in compiled code, and the small shapes must stay small.
import gc

# A stress mode collects at every allocation: the loops that only repeat are shorter there.
STRESS = hasattr(gc, 'stats') and gc.stats()['threshold'] < 20000


def trace(d):
    return (len(d), list(d.items()), sorted(d), [k in d for k in (0, 1, 'a', 'zz', 8, 16)])


# --- one key, lost and taken again -------------------------------------------
d = {}
assert trace(d) == (0, [], [], [False] * 6)
d['a'] = 1
assert trace(d) == (1, [('a', 1)], ['a'], [False, False, True, False, False, False])
d['a'] = 2                       # the same key: no new entry
assert d == {'a': 2} and len(d) == 1
del d['a']
assert trace(d) == (0, [], [], [False] * 6) and d == {}
assert d.get('a') is None and 'a' not in d
try:
    d['a']
    assert False
except KeyError:
    pass
d['zz'] = 3                      # the entry of the deleted key is taken again
assert trace(d) == (1, [('zz', 3)], ['zz'], [False, False, False, True, False, False])
assert d.pop('zz') == 3 and len(d) == 0 and list(d) == []
d[8] = 'x'                       # 8 and 16 share a slot in an index of eight
assert d == {8: 'x'} and 16 not in d and 0 not in d
d.clear()
assert len(d) == 0 and 8 not in d and list(d.items()) == []
d[16] = 'y'
assert d == {16: 'y'} and 8 not in d
assert d.popitem() == (16, 'y') and d == {}
try:
    d.popitem()
    assert False
except KeyError:
    pass
assert d.setdefault(0, []) == [] and d == {0: []}

# --- the second key: both in one block -----------------------------------------
for first, second in ((0, 16), (16, 0), (8, 16), (1, 17), ('a', 'b'), (3, 'c'), (-1, 15), (2 ** 40, 0)):
    d = {}
    d[first] = 'one'
    d[second] = 'two'
    assert list(d.items()) == [(first, 'one'), (second, 'two')], (first, second)
    assert d[first] == 'one' and d[second] == 'two' and len(d) == 2
    assert 99 not in d and 'q' not in d
    del d[first]
    assert list(d) == [second] and first not in d and d[second] == 'two'
    d[first] = 'again'
    assert list(d.items()) == [(second, 'two'), (first, 'again')]

# --- up to four keys and past them ---------------------------------------------
for n in range(1, 40):
    d = {}
    for i in range(n):
        d[i * 16] = i            # every key in the same slot of a small index
        assert len(d) == i + 1 and d[i * 16] == i
    assert list(d) == [i * 16 for i in range(n)]
    assert all(d[i * 16] == i for i in range(n)) and (n * 16) not in d
    for i in range(0, n, 2):
        del d[i * 16]
    assert list(d) == [i * 16 for i in range(1, n, 2)]
    for i in range(0, n, 2):
        d[i * 16] = -i
    assert sorted(d) == [i * 16 for i in range(n)] and len(d) == n

# deleted entries fill the block: the fifth entry leaves it
d = {}
d['a'] = 1
d['b'] = 2
del d['a']
d['c'] = 3
del d['b']
d['d'] = 4
assert list(d.items()) == [('c', 3), ('d', 4)]
d['e'] = 5
d['f'] = 6
assert list(d.items()) == [('c', 3), ('d', 4), ('e', 5), ('f', 6)]
assert 'a' not in d and 'b' not in d and d['f'] == 6

# emptied in the block, and filled again
d = {1: 1}
d[2] = 2
d.clear()
assert d == {} and 1 not in d
d[3] = 3
d[4] = 4
d[5] = 5
assert list(d.items()) == [(3, 3), (4, 4), (5, 5)]
del d[3], d[4], d[5]
assert d == {} and len(d) == 0
for i in range(10):
    d[i] = i
assert list(d) == list(range(10))

# --- copies have storage of their own --------------------------------------------
for n in range(0, 12):
    src = {}
    for i in range(n):
        src['k%d' % i] = i
    for copy in (src.copy(), dict(src), {**src}):
        assert copy == src and list(copy) == list(src)
        copy['new'] = -1
        assert 'new' not in src and len(src) == n and len(copy) == n + 1
        if n:
            del copy['k0']
            assert 'k0' in src and src['k0'] == 0 and 'k0' not in copy
            copy['k0'] = 'back'
            assert src['k0'] == 0
        copy.clear()
        assert len(src) == n and list(src.values()) == list(range(n))
    s = set(src)
    t = set(s)
    u = frozenset(s)
    t.add('more')
    assert 'more' not in s and len(s) == n and len(t) == n + 1 and len(u) == n
    if n:
        t.discard('k0')
        assert 'k0' in s and 'k0' in u
# a copy of a dict that lost its only key
d = {'a': 1}
del d['a']
c = d.copy()
c['b'] = 2
assert d == {} and c == {'b': 2}
s = {1}
s.discard(1)
t = set(s)
t.add(2)
assert s == set() and t == {2}

# --- literals, keywords, comprehensions -------------------------------------------
def lit(i):
    return {i: 'a'}, {i: 'a', i + 16: 'b'}, {i: 'a', i + 16: 'b', i + 32: 'c'}, {'k': i}

def kw(**k):
    return k

for i in range(300):
    a, b, c, e = lit(i)
    a[i + 8] = 'x'               # a literal of one key takes its second
    b[i + 1] = 'y'
    c[i + 2] = 'z'
    e['m'] = i
    e['n'] = i
    assert list(a.items()) == [(i, 'a'), (i + 8, 'x')]
    assert list(b.items()) == [(i, 'a'), (i + 16, 'b'), (i + 1, 'y')]
    assert list(c.items()) == [(i, 'a'), (i + 16, 'b'), (i + 32, 'c'), (i + 2, 'z')]
    assert e == {'k': i, 'm': i, 'n': i}
    assert kw() == {} and kw(a=i) == {'a': i} and kw(a=i, b=2) == {'a': i, 'b': 2}
    assert kw(a=1, b=2, c=3, d=4, e=i) == {'a': 1, 'b': 2, 'c': 3, 'd': 4, 'e': i}
    assert {k: i for k in 'x'} == {'x': i} and len({k: i for k in 'wxyz!'}) == 5
    assert {k for k in (i,)} == {i} and len({i, i + 1, i + 2, i + 3, i + 4}) == 5

# --- compiled code inserts through the index: it must never write a shared one ----
def fill(n):
    total = 0
    for i in range(n):
        d = {}
        d[i] = i                 # no storage -> one key
        del d[i]
        d[i + 8] = 1             # the deleted entry's place
        d[i + 16] = 2            # the second key
        d[i + 24] = 3
        d[i] = 4
        d[i + 32] = 5            # the fifth: out of the block
        e = {i: i}               # a literal of one key
        e[i + 8] = 6
        f = {}
        f[i] = 7
        f.clear()
        f[i + 8] = 8
        total += len(d) + len(e) + len(f) + d[i + 32] + e[i + 8] + f[i + 8]
        assert i + 16 in d and i not in f and list(e) == [i, i + 8]
    return total

FILLS = 300 if STRESS else 20000
assert fill(FILLS) == FILLS * (5 + 2 + 1 + 5 + 6 + 8)

# --- keys whose hash and equality run Python ------------------------------------
class Key:
    def __init__(self, v):
        self.v = v
    def __hash__(self):
        return [self.v % 4][0]
    def __eq__(self, other):
        return [self.v][0] == other.v

for n in range(1, 9):
    d = {}
    keys = [Key(i) for i in range(n)]
    for k in keys:
        d[k] = k.v
    assert len(d) == n and all(d[Key(i)] == i for i in range(n))
    assert Key(n) not in d
    for k in keys[::2]:
        del d[k]
    assert len(d) == n // 2 and all(Key(i) in d for i in range(1, n, 2))
    for k in keys[::2]:
        d[k] = -k.v
    assert len(d) == n and [d[k] for k in keys] == [(-i if i % 2 == 0 else i) for i in range(n)]

# iteration notices a change of shape
d = {'a': 1}
try:
    for k in d:
        d['b'] = 2
    assert False
except RuntimeError:
    pass
d = {'a': 1, 'b': 2, 'c': 3, 'd': 4}
try:
    for k in d:
        d['e'] = 5
    assert False
except RuntimeError:
    pass

# --- the small shapes stay small ---------------------------------------------------
# What a major collection finds alive counts the buffers of dicts: a list of n
# dicts, each with its entries. (16 bytes of the list for each, 64 of dict.)
# Only where gc.stats() tells the bytes (not under CPython).
def sizes():
    def alive():
        gc.collect()
        return gc.stats()['live_bytes']

    def each(build, n=1000 if STRESS else 20000):
        before = alive()
        keep = [build(i) for i in range(n)]
        after = alive()
        assert len(keep) == n
        return (after - before) / n

    def one(i):
        d = {}
        d[i] = i
        return d

    def two(i):
        d = {}
        d[i] = i
        d[i + 1] = i
        return d

    def four(i):
        d = {}
        d[i] = d[i + 1] = d[i + 2] = d[i + 3] = i
        return d

    def gone(i):
        d = {}
        d[i] = i
        del d[i]
        return d

    empty = each(lambda i: {})
    single = each(one)
    assert empty < 88, empty                  # no buffer at all, and no index counted
    assert single < empty + 48, (empty, single)       # one entry: 40 bytes
    assert each(gone) < empty + 48
    assert each(lambda i: {'id': i}) < empty + 48
    assert each(lambda i: {i}) < empty + 48           # a set of one
    assert each(two) < empty + 200, each(two)         # the block: 192 bytes
    assert each(four) < empty + 200

# --- nothing is left behind ----------------------------------------------------------
# Builds with asserts count the blocks dicts and sets hold (gc.stats()): every
# shape built, changed, copied and dropped must give all of them back.
def churn(n):
    total = 0
    for i in range(n):
        a = {}; a[i] = 1
        b = {}; b[i] = 1; b[i + 1] = 2
        c = {}; c[i] = 1; c[i + 1] = 2; c[i + 2] = 3; c[i + 3] = 4; c[i + 4] = 5
        d = {}; d[i] = 1; del d[i]; d[i + 8] = 2
        e = {}; e[i] = 1; e[i + 1] = 2; e.clear(); e[i] = 3
        f = a.copy(); g = b.copy(); h = c.copy(); f[0] = 0; g[0] = 0; h[0] = 0
        s = {i}; u = set(s); u.add(i + 1); v = {i, i + 1, i + 2}; w = set(v); w.add(0); w.add(-1); w.add(-2)
        k = {'a': i}; k['b'] = i; m = {'a': i, 'b': 2}; m['c'] = 1; m['d'] = 2; m['e'] = 3
        big = {j: j for j in range(i % 40)}
        for j in range(0, i % 40, 2):
            del big[j]
        total += len(a) + len(b) + len(c) + len(d) + len(e) + len(f) + len(g) + len(h) + len(u) + len(w) + len(k) + len(m) + len(big)
    return total

def leaks():
    churn(50)
    gc.collect()
    before = gc.stats()['dict_blocks']
    churn(100 if STRESS else 3000)
    gc.collect()
    after = gc.stats()['dict_blocks']
    assert after == before, (before, after)

if hasattr(gc, 'stats'):
    sizes()
    if 'dict_blocks' in gc.stats():
        leaks()
print('ok')
