"""Tuples and instances allocated by compiled code itself.

A small tuple, and an instance of a class whose __init__ only stores its
arguments, are carved from the allocator's current block by the machine code
(the helper takes over when the block is full, a collection is due or the
class is no longer what was compiled). The objects must be ordinary ones:
collected, moved, compared, hashed, extended and subclassed as any other.
"""
import gc


# --- tuples ---
def pairs(n):
    out = []
    for i in range(n):
        out.append((i, i + 1))
    return out


def mixed_tuples(n):
    out = []
    for i in range(n):
        out.append((i, 'k%d' % (i & 7), i * 0.5, None, True, (i, i), [i], i - 1))
    return out


def singles(n):
    return [(i,) for i in range(n)]


for _ in range(4):
    ps = pairs(3000)
    assert len(ps) == 3000 and ps[0] == (0, 1) and ps[2999] == (2999, 3000)
    assert all(type(p) is tuple and len(p) == 2 for p in ps)
    assert len(set(ps)) == 3000 and hash(ps[5]) == hash((5, 6))
    ms = mixed_tuples(800)
    assert ms[9] == (9, 'k1', 4.5, None, True, (9, 9), [9], 8)
    assert ms[9][6] is not ms[10][6]
    ss = singles(500)
    assert ss[77] == (77,) and len(ss[77]) == 1


def churn(n):
    """Garbage and survivors mixed: blocks fill, collections run, objects move."""
    keep = []
    for i in range(n):
        t = (i, str(i), (i, i))
        if i % 97 == 0:
            keep.append(t)
    return keep


for _ in range(3):
    kept = churn(60000)
    gc.collect()
    assert len(kept) == 619
    for j, t in enumerate(kept):
        i = j * 97
        assert t == (i, str(i), (i, i))


def swap(n):
    a, b = 1, 2
    for i in range(n):
        a, b = b, a + b & 0xffff
        t = (a, b)
        a, b = t
    return a, b


assert swap(5000) == swap(5000)
x, y = 1, 2
for i in range(5000):
    x, y = y, x + y & 0xffff
assert swap(5000) == (x, y)


# --- instances ---
class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __eq__(self, other):
        return type(other) is Point and self.x == other.x and self.y == other.y

    def __hash__(self):
        return hash((self.x, self.y))


class Tagged:
    def __init__(self, value):
        self.value = value
        self.tag = None
        self.count = 0
        self.kind = 'leaf'


def points(n):
    return [Point(i, -i) for i in range(n)]


def tagged(n):
    out = []
    for i in range(n):
        out.append(Tagged(i))
    return out


for _ in range(4):
    pts = points(3000)
    assert all(type(p) is Point for p in pts)
    assert pts[42].x == 42 and pts[42].y == -42
    assert pts[42] == Point(42, -42) and pts[42] != pts[43]
    assert len(set(pts)) == 3000
    assert pts[7].__dict__ == {'x': 7, 'y': -7}
    ts = tagged(1500)
    t = ts[100]
    assert (t.value, t.tag, t.count, t.kind) == (100, None, 0, 'leaf')
    assert list(t.__dict__) == ['value', 'tag', 'count', 'kind']

# an instance made in line grows like any other
p = points(600)[599]
p.z = 9
p.w = 'more'
p.extra = [1, 2]
assert (p.x, p.y, p.z, p.w, p.extra) == (599, -599, 9, 'more', [1, 2])
del p.x
assert not hasattr(p, 'x') and p.__dict__ == {'y': -599, 'z': 9, 'w': 'more', 'extra': [1, 2]}
for q in points(600):
    q.a1 = 1; q.a2 = 2; q.a3 = 3; q.a4 = 4; q.a5 = 5
    assert q.a5 - q.a1 == 4
# ...and later instances of the class, now wider, are still right
for _ in range(3):
    pts = points(2000)
    assert pts[1999].x == 1999 and pts[1999].__dict__ == {'x': 1999, 'y': -1999}
    pts[5].a5 = 'five'
    assert pts[5].a5 == 'five' and not hasattr(pts[6], 'a5')


def survivors(n):
    keep = []
    for i in range(n):
        p = Point(i, [i])
        if i % 101 == 0:
            keep.append(p)
    return keep


for _ in range(3):
    kept = survivors(50000)
    gc.collect()
    assert [p.x for p in kept] == list(range(0, 50000, 101))
    assert all(p.y == [p.x] for p in kept)


# --- trees: the allocation under recursion ---
class Node:
    def __init__(self, left, right):
        self.left = left
        self.right = right


def make(d):
    if d == 0:
        return Node(None, None)
    return Node(make(d - 1), make(d - 1))


def count(n):
    if n.left is None:
        return 1
    return 1 + count(n.left) + count(n.right)


def make_t(d):
    if d == 0:
        return (None, None)
    return (make_t(d - 1), make_t(d - 1))


def count_t(t):
    l, r = t
    if l is None:
        return 1
    return 1 + count_t(l) + count_t(r)


long_lived = make(13)
for _ in range(12):
    assert count(make(11)) == 4095
    assert count_t(make_t(11)) == 4095
gc.collect()
assert count(long_lived) == 16383


# --- the class changes under the loop ---
class Box:
    def __init__(self, v):
        self.v = v


def boxes(n):
    return [Box(i) for i in range(n)]


for _ in range(3):
    assert sum(b.v for b in boxes(2000)) == 1999000

made = []


def loud_init(self, v):
    self.v = v * 2
    made.append(v)


plain_init = Box.__init__
Box.__init__ = loud_init
assert sum(b.v for b in boxes(2000)) == 2 * 1999000 and len(made) == 2000
Box.__init__ = plain_init
for _ in range(3):
    assert sum(b.v for b in boxes(2000)) == 1999000
assert len(made) == 2000

Box.shared = 'class attribute'
bs = boxes(2000)
assert bs[3].shared == 'class attribute' and bs[3].__dict__ == {'v': 3}

finalized = []
Box.__del__ = lambda self: finalized.append(self.v)
bs = boxes(1000)
del bs
gc.collect()
assert len(finalized) > 0
del Box.__del__


class Sub(Box):
    pass


class SubInit(Box):
    def __init__(self, v):
        Box.__init__(self, v + 1)
        self.sub = True


def subs(n):
    out = []
    for i in range(n):
        out.append(Sub(i))
        out.append(Box(i))
        out.append(SubInit(i))
    return out


for _ in range(4):
    ss = subs(900)
    assert type(ss[0]) is Sub and type(ss[1]) is Box and type(ss[2]) is SubInit
    assert ss[300].v == 100 and ss[301].v == 100 and ss[302].v == 101 and ss[302].sub
    assert not hasattr(ss[300], 'sub')


# a class swapped for another under the same name
def named(n):
    return [Thing(i) for i in range(n)]


class Thing:
    def __init__(self, a):
        self.a = a


for _ in range(3):
    assert named(1500)[9].a == 9
First = Thing


class Thing:
    def __init__(self, a):
        self.b = a + 1


for _ in range(3):
    ts = named(1500)
    assert type(ts[9]) is Thing and type(ts[9]) is not First
    assert ts[9].b == 10 and not hasattr(ts[9], 'a')

# wrong arity still raises
try:
    [Point(i) for i in range(10)]
    assert False
except TypeError:
    pass


class Slotted:
    __slots__ = ('a', 'b')

    def __init__(self, a, b):
        self.a = a
        self.b = b


def slotted(n):
    return [Slotted(i, i) for i in range(n)]


for _ in range(3):
    s = slotted(1500)[700]
    assert s.a == 700 and s.b == 700
