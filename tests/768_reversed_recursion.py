"""reversed() as an iterator; recursion that ends in RecursionError.

reversed(seq) is lazy: an iterator over the sequence protocol (or what
__reversed__ gives), not a list. A recursion deeper than the native stack
allows raises RecursionError whatever sys.setrecursionlimit says, and one
within the limit is not cut short by the size of its frames.
"""
import sys
from collections import deque


# --- reversed ---
assert list(reversed([1, 2, 3])) == [3, 2, 1]
assert list(reversed('abc')) == ['c', 'b', 'a']
assert list(reversed((1, 2))) == [2, 1]
assert list(reversed([])) == [] and list(reversed('')) == []
assert list(reversed(range(3))) == [2, 1, 0]
assert list(reversed(range(10, 0, -3))) == [1, 4, 7, 10]
assert list(reversed(range(0, 10, 3))) == [9, 6, 3, 0]
assert list(reversed(range(5, 5))) == []
assert list(reversed(range(-3, 4, 2))) == [3, 1, -1, -3]
r = reversed([1, 2, 3])
assert iter(r) is r and r != [3, 2, 1]
assert (next(r), next(r), next(r), next(r, 'end'), next(r, 'end')) == (3, 2, 1, 'end', 'end')
d = {'a': 1, 'b': 2, 'c': 3}
assert list(reversed(d)) == ['c', 'b', 'a']
assert list(reversed(d.keys())) == ['c', 'b', 'a']
assert list(reversed(d.values())) == [3, 2, 1]
assert list(reversed(d.items())) == [('c', 3), ('b', 2), ('a', 1)]
assert list(reversed(deque([1, 2, 3]))) == [3, 2, 1]


class Seq:
    def __len__(self):
        return 3

    def __getitem__(self, i):
        return i * 10


class Own:
    def __reversed__(self):
        return iter('xyz')


class Refuses:
    __reversed__ = None

    def __len__(self):
        return 1

    def __getitem__(self, i):
        return 0


assert list(reversed(Seq())) == [20, 10, 0]
assert list(reversed(Own())) == ['x', 'y', 'z']
for bad in (Refuses(), 5, {1, 2}, iter([1]), None):
    try:
        reversed(bad)
        assert False
    except TypeError:
        pass

# the list changes under the iterator
xs = [1, 2, 3, 4, 5]
it = reversed(xs)
assert next(it) == 5
del xs[2:]
assert list(it) == []
xs = [1, 2, 3]
it = reversed(xs)
xs.append(4)
assert list(it) == [3, 2, 1]


def total_reversed(xs, n):
    t = 0
    for i in reversed(range(n)):
        t += i
    for x in reversed(xs):
        t += x
    return t


for _ in range(300):
    assert total_reversed([1, 2, 3] * 20, 100) == 4950 + 120
assert ''.join(reversed('hola')) == 'aloh'
assert sorted(reversed([3, 1, 2])) == [1, 2, 3]
assert tuple(reversed((1, 2, 3))) == (3, 2, 1)
assert sum(reversed([1.5, 2.5])) == 4.0


# --- recursion ---
def depth(n):
    if n == 0:
        return 0
    return 1 + depth(n - 1)


def wide(n, a=1, b=2, c=3, d=4, e=5, f=6, g=7, h=8):
    """Many registers per frame: the default limit is reached all the same."""
    p, q, r, s = a + b, c + d, e + f, g + h
    if n == 0:
        return p + q + r + s
    return wide(n - 1, a, b, c, d, e, f, g, h)


limit = sys.getrecursionlimit()
assert depth(limit - 100) == limit - 100
assert wide(limit - 100) == 36
for f in (depth, wide):
    for _ in range(3):
        try:
            f(limit * 4)
            assert False
        except RecursionError:
            pass
assert depth(50) == 50

# With the limit out of the way the native stack ends the recursion: the right
# answer or RecursionError, never a crash.
sys.setrecursionlimit(10 ** 7)
try:
    for f, expected in ((depth, 300000), (wide, 36)):
        for _ in range(2):
            try:
                assert f(300000) == expected
            except RecursionError:
                pass
            assert f(100) in (100, 36)
    assert depth(2500) == 2500


    def mutual_a(n):
        return 0 if n == 0 else 1 + mutual_b(n - 1)


    def mutual_b(n):
        return 0 if n == 0 else 1 + mutual_a(n - 1)


    assert mutual_a(2000) == 2000
    try:
        assert mutual_a(300000) == 300000
    except RecursionError:
        pass
    assert mutual_a(2000) == 2000
finally:
    sys.setrecursionlimit(limit)
assert depth(limit - 100) == limit - 100


# --- calls of functions that no longer exist do not confuse their callers ---
def make_pair(k):
    ns = {}
    exec('def ping(n):\n    return 0 if n == 0 else %d + pong(n - 1)\n'
         'def pong(n):\n    return 0 if n == 0 else 1 + ping(n - 1)\n' % k, ns)
    return ns['ping']


for k in range(1, 40):
    ping = make_pair(k)
    for _ in range(40):
        assert ping(60) == 30 * k + 30


# --- xs.append(v) as a call ---
class Doubler(list):
    def append(self, x):
        list.append(self, x * 2)


class Counter:
    def __init__(self):
        self.n = 0

    def append(self, x):
        self.n += x


def fill(out, n):
    for i in range(n):
        out.append(i)
    return out


def results(n):
    xs, rs = [], []
    for i in range(n):
        rs.append(xs.append(i))
    return rs


for _ in range(5):
    assert fill([], 3000)[-1] == 2999
    assert fill([0.5], 3000)[:3] == [0.5, 0, 1]
    assert fill(['s'], 10) == ['s'] + list(range(10))
assert fill(Doubler(), 3000)[-1] == 5998
assert fill(Counter(), 3000).n == sum(range(3000))
assert len(fill(deque(), 3000)) == 3000
assert fill([], 3000)[-1] == 2999
assert results(2000) == [None] * 2000


def fill_kinds(n):
    a, b, c = [], [], []
    for i in range(n):
        a.append(i * 0.5)
        b.append('s')
        c.append((i, None))
    return a, b, c


for _ in range(5):
    a, b, c = fill_kinds(2000)
    assert a[1999] == 999.5 and b == ['s'] * 2000 and c[7] == (7, None)


# --- nested loops over lists of lists ---
def cells(rows):
    t = 0
    for row in rows:
        for v in row:
            t += v
    return t


rows = [[r + c for c in range(9)] for r in range(700)]
for _ in range(6):
    assert cells(rows) == sum(r + c for r in range(700) for c in range(9))
assert cells([(1, 2), [3], range(4), [0.5]] * 50) == 50 * (3 + 3 + 6 + 0.5)
assert cells(rows) == sum(r + c for r in range(700) for c in range(9))
