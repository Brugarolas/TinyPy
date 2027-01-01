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

# A comprehension's inserts are compiled in line for int keys, into a dict
# that keeps no hashes: one that does (a key of another kind came first) is
# left to the runtime, and the slot is the runtime's for any int.
WIDE = [0, -1, -2, -17, 2 ** 31, 2 ** 32, 2 ** 32 + 1, 2 ** 40 + 5, -(2 ** 33), 2 ** 62, -(2 ** 62)] + list(range(3, 90, 7))
MIXED = ['a', 'bb'] + list(range(60)) + ['a longer string than seven'] + list(range(100, 130))

def comprehend(n):
    total = 0
    for i in range(n):
        wide = {k: i for k in WIDE}
        mixed = {k: i for k in MIXED}
        late = {k: i for k in WIDE}
        late['text'] = i             # hashes from here on
        for k in WIDE:
            assert wide[k] == i and late[k] == i
        for k in MIXED:
            assert mixed[k] == i
        total += len(wide) + len(mixed) + len(late)
        assert 1 not in wide and 61 not in mixed and 'b' not in mixed and late['text'] == i
    return total

COMPREHENSIONS = 40 if STRESS else 600
assert comprehend(COMPREHENSIONS) == COMPREHENSIONS * (len(WIDE) + len(MIXED) + len(WIDE) + 1)

# ... in an index of more than 65536 slots too, where the high half of a key
# reaches the slot.
def high(n):
    return {(i << 33) + i: i for i in range(n)}

for n in (12, 70000, 70001):
    d = high(n)
    assert len(d) == n and all(d[(i << 33) + i] == i for i in range(0, n, 7))
    assert d[((n - 1) << 33) + n - 1] == n - 1 and (n << 33) + n not in d and n - 1 not in d or n == 1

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

# --- hashes: a dict of ints keeps none, any other key brings them ------------------
# (An entry has no hash beside it: a dict whose keys are all ints reads it off
# the key; from its first key of another kind it keeps 32 bits of each.)
for n in range(0, 12):                   # ints first, in every shape, then a key of another kind
    for late in ('s', 'a longer string than seven bytes', 2.5, (1, 2), None, Key(3)):
        d = {}
        for i in range(n):
            d[i * 8] = i
        d[late] = 'late'
        assert len(d) == n + 1 and d[late] == 'late'
        assert all(d[i * 8] == i for i in range(n)), (n, late)
        assert list(d)[:n] == [i * 8 for i in range(n)] and (n * 8) not in d and 'absent' not in d
        for i in range(0, n, 2):
            del d[i * 8]
        for i in range(n, n + 30):       # growth and rebuilds with the hashes beside
            d[i * 8] = i
            d['k%d' % i] = i
        assert all(d[i * 8] == i for i in range(1, n, 2)) and all(d['k%d' % i] == i for i in range(n, n + 30))
        assert d[late] == 'late' and len(d) == n - (n + 1) // 2 + 61
        c = d.copy()
        del d[late]
        assert late not in d and c[late] == 'late' and len(c) == len(d) + 1

for n in range(1, 10):                   # and the other way: strings first, then ints
    d = {}
    for i in range(n):
        d['s%d' % i] = i
    for i in range(n):
        d[i] = -i
    assert [d['s%d' % i] for i in range(n)] == list(range(n)) and [d[i] for i in range(n)] == [-i for i in range(n)]
    assert len(d) == 2 * n and n not in d and 's' not in d

# numbers that are equal are one key, whatever they are and whatever the dict keeps
for build in (lambda: {}, lambda: {'s': 0}):
    d = build()
    d[1] = 'int'
    assert d[1.0] == 'int' and d[True] == 'int' and 1.5 not in d and 2 not in d
    d[1.0] = 'float'                     # the same key: its value changes, the key stays
    d[True] = 'bool'
    assert d[1] == 'bool' and [k for k in d if k != 's'] == [1] and type([k for k in d if k != 's'][0]) is int
    d[2.0] = 'two'
    assert d[2] == 'two' and 2 in d
    d[0.0] = 'zero'
    assert d[0] == 'zero' and 0.0 in d
    del d[0], d[1], d[2]
    assert len(d) == (0 if 's' not in d else 1)
for n in (1, 3, 6, 20):
    d = {float(i): i for i in range(n)}
    assert all(d[i] == i for i in range(n)) and n not in d
    d = {i: i for i in range(n)}
    assert all(d[float(i)] == i for i in range(n)) and float(n) not in d and 0.5 not in d

# strings: inside the value or on the heap, the same string is the same key
short, long = 'abc', 'a string that does not fit in a value'
for n in (1, 2, 5, 9):
    d = {}
    for i in range(n):
        d[short + str(i)] = i
        d[long + str(i)] = -i
    assert all(d['ab' + 'c' + str(i)] == i for i in range(n))            # built again: other objects
    assert all(d[''.join([long, str(i)])] == -i for i in range(n))
    assert (short + str(n)) not in d and (long + str(n)) not in d and '' not in d
d = {'': 0, 'a': 1, 'ab': 2, 'abcdefg': 7, 'abcdefgh': 8}
assert [d[''.join(list(k))] for k in d] == [0, 1, 2, 7, 8] and 'abcdef' not in d and 'abcdefghi' not in d


# Keys are compared without their kept hashes where that is as cheap: an int
# with an int, a short string with a short string. Never one kind with the
# other: the empty string has the payload of no int, 'a' is not 97.
def kinds(base):
    d = {}
    for j in range(6):
        d[base + j] = j
    d['k'] = -1                           # from here on the dict keeps hashes
    found = 0
    for probe in ('', 'a', 'k', 'kk', 'a string that is not inside its value'):
        if probe in d:
            found += 1
            assert d[probe] == -1 and probe == 'k', (base, probe)
        assert d.get(probe, None) == (-1 if probe == 'k' else None), (base, probe)
    for j in range(6):
        assert d[base + j] == j and (base + j) in d
    assert (base + 6) not in d and (base - 1) not in d
    e = {'': 1, 'a': 2}                   # short strings first, ints after
    for j in range(5):
        e[base + j] = j
    assert e[''] == 1 and e['a'] == 2 and len(e) == 7 and 0.5 not in e
    for j in range(5):
        assert e[base + j] == j
    return found
for base in range(-40, 300 if not STRESS else 40):
    assert kinds(base) == 1
assert kinds(97) == 1 and kinds(0) == 1 and kinds(1 << 40) == 1

class SameText:                          # equal to a string, with its hash
    def __init__(self, v):
        self.v = v
    def __hash__(self):
        return hash(self.v)
    def __eq__(self, other):
        return self.v == other


d = {'abc': 1, 'a key of more than seven bytes': 2, 5: 3}
assert d[SameText('abc')] == 1 and d[SameText('a key of more than seven bytes')] == 2 and SameText('x') not in d
d[SameText('abc')] = 10                  # equal to a key that is there: that key stays
assert d['abc'] == 10 and len(d) == 3 and type(list(d)[0]) is str
d = {'only': 1}
assert d[SameText('only')] == 1 and SameText('other') not in d
# ... and the other way: the object is the key, a string asks for it
d = {SameText('abc'): 1, SameText('a key of more than seven bytes'): 2}
assert d['abc'] == 1 and d[''.join(['a key of more ', 'than seven bytes'])] == 2
assert 'abd' not in d and 'a key of more than seven byteS' not in d and '' not in d
d['abc'] = 10                            # equal to a key that is there: that key stays
assert len(d) == 2 and d['ab' + 'c'] == 10 and all(type(k) is SameText for k in d)
d['abd'] = 3
assert len(d) == 3 and d['abd'] == 3 and d['abc'] == 10
def asked(d, keys, n):                   # the same from a compiled loop
    found = 0
    for i in range(n):
        for k in keys:
            if k in d:
                found += d[k]
    return found
assert asked(d, ['abc', 'abd', 'abe', 'a key of more than seven bytes'], 300) == 300 * (10 + 3 + 2)


class Same:                              # equal to an int, with its hash
    def __init__(self, v):
        self.v = v
    def __hash__(self):
        return hash(self.v)
    def __eq__(self, other):
        return self.v == other


for n in (1, 2, 4, 5, 30):
    d = {i: i for i in range(n)}         # a dict of ints is asked about a key that is not one
    assert all(d[Same(i)] == i for i in range(n)) and Same(n) not in d and Same('s') not in d
    d[Same(0)] = 'same'                  # the key there stays
    assert d[0] == 'same' and len(d) == n and all(type(k) is int for k in d)
    d[Same(n)] = 'new'                   # one that is not there: the dict keeps hashes from here
    assert d[n] == 'new' and len(d) == n + 1 and all(d[i] == i for i in range(1, n))

# a key whose __eq__ changes the dict it is looked up in
class Grower:
    def __init__(self, d, count):
        self.d = d
        self.count = count
        self.asked = 0
    def __hash__(self):
        return 7
    def __eq__(self, other):
        self.asked += 1
        if self.asked == 1:
            for i in range(self.count):
                self.d[1000 + i] = i     # other buffers, another index
        return self is other


for n in (1, 2, 3, 4, 5, 12):
    for count in (1, 3, 4, 40):
        d = {}
        for i in range(n):
            d[7 + 16 * i * 1024] = i     # keys in the slot of the Grower's hash
        g = Grower(d, count)
        d[g] = 'grower'
        assert d[g] == 'grower' and len(d) == n + count + 1, (n, count, len(d))
        assert all(d[7 + 16 * i * 1024] == i for i in range(n)) and all(d[1000 + i] == i for i in range(count))
        assert g in d and Grower(d, 0) not in d

# a wide index (65536 slots and more) and the way back to few keys
d = {}
for i in range(40000):
    d[i * 3] = i
assert len(d) == 40000 and d[39999 * 3] == 39999 and 1 not in d
d['text'] = 'late'
assert d['text'] == 'late' and d[3] == 1 and d[119997] == 39999
for i in range(39990):
    del d[i * 3]
assert len(d) == 11 and d['text'] == 'late' and sorted(k for k in d if k != 'text') == [i * 3 for i in range(39990, 40000)]
d = {'k%d' % i: i for i in range(40000)}
assert d['k0'] == 0 and d['k39999'] == 39999 and 'k40000' not in d and len(d) == 40000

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
    assert each(two) < empty + 168, each(two)         # the block: 160 bytes
    assert each(four) < empty + 168
    text = each(lambda i: {'id': i})                  # one entry and its hash
    assert empty + 34 < text < empty + 44, (empty, text)

    def seven(i):
        d = {}
        for j in range(7):
            d[i + j] = j
        return d

    # eight entries and an index of 32 slots: sixteen hold six keys
    assert empty + 310 < each(seven) < empty + 330, each(seven)
    assert each(lambda i: {'id': i, 'x': 1}) < empty + 96           # a literal: two entries, hashes, an index
    assert each(lambda i: {'id': i, 'x': 1, 'y': 2}) < empty + 132
    assert each(lambda i: {i: 1, i + 1: 2, i + 2: 3}) < empty + 120  # ints: no hashes

    def texts(i):
        d = {}
        d['a'] = i
        d['b'] = i
        return d

    assert each(texts) < empty + 184, each(texts)     # the block with hashes: 176 bytes
    assert 52 < empty < 64, empty                     # the object: 40 bytes, and its place in a list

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
