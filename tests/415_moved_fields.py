# An instance keeps its fields in itself: the shape after the header, then one
# value per attribute, as many as its class's instances have been seen to
# reach (the first ones: as many as the class's __init__ methods store into
# self, four at least). One that is given more moves them to a block of its
# own and works the same from there: reads, writes, new attributes, deletions,
# __dict__, pickle, the collector. The block is given back when it dies.
#
# gc.stats()['shape_blocks'] counts those blocks: what says here that an
# instance moved, or did not. Under CPython only the values are checked.
import gc
import pickle

STATS = hasattr(gc, 'stats')
STRESS = STATS and gc.stats()['threshold'] < 20000


def blocks():
    return gc.stats()['shape_blocks'] if STATS else 0


ALIVE = []                                     # no block is given back while blocks are counted


def moved(make):
    """How many blocks making the object took."""
    before = blocks()
    obj = make()
    ALIVE.append(obj)
    return obj, blocks() - before


NAMES = ['n%d' % i for i in range(200)]
NAMED = set(NAMES)


def fill(obj, first, last):
    for i in range(first, last):
        setattr(obj, NAMES[i], i)
    return obj


def check(obj, count, base=0):
    for i in range(count):
        assert getattr(obj, NAMES[i]) == i + base, (count, i, getattr(obj, NAMES[i]))
    assert not hasattr(obj, NAMES[count])
    # in the order they were first set
    assert [name for name in obj.__dict__ if name in NAMED] == NAMES[:count]


# --- growing past the room: every size around the edges -----------------------

class Plain:
    pass


for count in (0, 1, 3, 4, 5, 8, 9, 31, 32, 33, 64, 65, 125, 126, 127, 128, 129, 150):
    obj = fill(Plain(), 0, count)
    ALIVE.append(obj)
    check(obj, count)
    # the same attributes again: no new slot, the values change
    for i in range(count):
        setattr(obj, NAMES[i], i + 1000)
    check(obj, count, 1000)
    assert len(obj.__dict__) == count

# --- the first instances are sized by what __init__ stores into self ----------

class Twelve:
    def __init__(self):
        self.a = 1; self.b = 2; self.c = 3; self.d = 4
        self.e = 5; self.f = 6; self.g = 7; self.h = 8
        self.i = 9; self.j = 10; self.k = 11; self.l = 12


obj, took = moved(Twelve)
assert took == 0, took
assert (obj.a, obj.f, obj.l) == (1, 6, 12)
before = blocks()
obj.extra = 13                                 # one more than __init__ said
if STATS: assert blocks() == before + 1
assert (obj.a, obj.f, obj.l, obj.extra) == (1, 6, 12, 13)
assert list(obj.__dict__) == list('abcdefghijkl') + ['extra']


class Base:
    def __init__(self):
        self.b0 = 0; self.b1 = 1; self.b2 = 2; self.b3 = 3; self.b4 = 4


class Derived(Base):
    def __init__(self):
        Base.__init__(self)
        self.d0 = 10; self.d1 = 11; self.d2 = 12; self.d3 = 13
        self.b0 = 100                          # a name of the base again: one slot


obj, took = moved(Derived)
assert took == 0, took
assert (obj.b0, obj.b4, obj.d0, obj.d3) == (100, 4, 10, 13)


class Captured:
    def __init__(self):
        self.a = 1; self.b = 2; self.c = 3
        self.d = 4; self.e = 5; self.f = 6
        self.get = lambda: self.a + self.f     # self lives in a cell here


obj, took = moved(Captured)
assert took == 0, took
assert obj.get() == 7


class Other:
    def __init__(this, peer):
        this.a = 1; this.b = 2; this.c = 3     # the first parameter by another name
        this.d = 4; this.e = 5; this.f = 6
        peer.seen = this                       # not an attribute of this one


peer = Plain()
obj, took = moved(lambda: Other(peer))
assert took == 0, took
assert (obj.a, obj.f) == (1, 6) and peer.seen is obj

# A dataclass stores its fields from a loop over their names: what it declares
# is what sizes its first instances.
try:
    from dataclasses import dataclass
except ImportError:
    dataclass = None

if dataclass is not None:
    @dataclass
    class Record:
        a: int
        b: int
        c: int = 3
        d: int = 4
        e: int = 5
        f: int = 6
        g: int = 7
        h: int = 8
        i: int = 9

    obj, took = moved(lambda: Record(1, 2))
    assert took == 0, took
    assert (obj.a, obj.b, obj.c, obj.i) == (1, 2, 3, 9)
    assert obj == Record(1, 2) and obj != Record(1, 3)

# Attributes set outside __init__: the first instance finds out (it moves its
# fields), the class learns, and those made afterwards have the room.
class Late:
    def __init__(self):
        self.a = 1

    def setup(self):
        self.b = 2; self.c = 3; self.d = 4; self.e = 5; self.f = 6; self.g = 7


def late():
    obj = Late()
    obj.setup()
    return obj


first, took = moved(late)
if STATS: assert took == 1, took
second, took = moved(late)
assert took == 0, took
for obj in (first, second):
    assert (obj.a, obj.b, obj.g) == (1, 2, 7)
    assert list(obj.__dict__) == ['a', 'b', 'c', 'd', 'e', 'f', 'g']

# More than an instance ever keeps in itself (32): every instance moves.
SOURCE = 'class Huge:\n    def __init__(self, base):\n' + ''.join(
    '        self.h%d = base + %d\n' % (i, i) for i in range(140))
scope = {}
exec(SOURCE, scope)
Huge = scope['Huge']
for round in range(12):                        # the stores of __init__ get their caches
    obj, took = moved(lambda: Huge(round))
    if STATS: assert took == 1, (round, took)
    for i in range(140):
        assert getattr(obj, 'h%d' % i) == round + i
    assert len(obj.__dict__) == 140
    assert obj.h0 == round and obj.h33 == round + 33 and obj.h139 == round + 139

# --- the block is given back ---------------------------------------------------

def churn(n):
    keep = []
    for i in range(n):
        obj = fill(Plain(), 0, 40 + i % 7)
        if i % 10 == 0: keep.append(obj)
    return keep


def survivors(n):
    keep = churn(n)
    gc.collect()                               # the ones kept are old now, the others dead
    held = blocks()
    for i, obj in enumerate(keep):
        check(obj, 40 + (i * 10) % 7)
    return held, len(keep)


gc.collect()
base = blocks()
held, count = survivors(300 if STRESS else 3000)
if STATS: assert held == base + count, (base, held, count)
gc.collect()                                   # (a frame's registers may keep a dead list until it returns)
gc.collect()
if STATS: assert blocks() == base, (base, blocks())

# --- one site, instances of both kinds -----------------------------------------

class Mixed:
    def __init__(self, v):
        self.v = v
        self.w = v + 1


def total(objs):
    t = 0
    for o in objs:
        t += o.v + o.w + o.x
    return t


def bump(objs):
    for o in objs:
        o.v += 1
        o.x = o.x + 1


def method_sum(objs):
    t = 0
    for o in objs:
        t += o.both()
    return t


Mixed.both = lambda self: self.v + self.w

gc.collect()
before = blocks()
many = [Mixed(i) for i in range(40)]           # made before the class knows `x`
for o in many: o.x = 1                         # the first eight have room for it, the others move
if STATS: assert blocks() == before + 32, blocks() - before
inside, outside = many[:8], many[8:]
V, W, X = list(range(40)), list(range(1, 41)), [1] * 40
for round in range(80):
    assert total(inside) == sum(V[:8]) + sum(W[:8]) + sum(X[:8])
    assert total(outside) == sum(V[8:]) + sum(W[8:]) + sum(X[8:])
    assert total(many) == sum(V) + sum(W) + sum(X)
    assert method_sum(many) == sum(V) + sum(W)
    bump(many)
    V = [v + 1 for v in V]
    X = [x + 1 for x in X]
    for i in range(0, 40, 3):
        many[i].w -= round
        W[i] -= round

# A new attribute on an instance that has moved, from one site, many times.
def add_y(o, value):
    o.y = value
    return o.y + o.v


class Growing:
    def __init__(self, v):
        self.v = v


grown = []
for i in range(300):
    o = fill(Growing(i), 0, 5 + i % 3)         # 6 to 8 attributes: the later ones fit, the first do not
    assert add_y(o, i * 2) == i * 3
    grown.append(o)
for i, o in enumerate(grown):
    assert o.y == i * 2 and o.v == i
    check(o, 5 + i % 3)

# --- deletions, __dict__, pickle, copies of an instance that has moved ---------

big = fill(Plain(), 0, 50)
del big.n10
assert not hasattr(big, 'n10') and big.n9 == 9 and big.n11 == 11
try:
    del big.n10
    assert False
except AttributeError:
    pass
big.n10 = 'again'
assert big.n10 == 'again' and len(big.__dict__) == 50
assert sorted(vars(big)) == sorted(NAMES[:50])
clone = pickle.loads(pickle.dumps(big))
assert clone is not big and clone.n0 == 0 and clone.n49 == 49 and clone.n10 == 'again'
assert sorted(vars(clone)) == sorted(vars(big))
assert [getattr(clone, name) for name in vars(big)] == [getattr(big, name) for name in vars(big)]

# --- the collector: moved instances that are old, holding young objects --------

class Node:
    def __init__(self, v):
        self.v = v
        self.next = None


def chain(n):
    nodes = [fill(Node(i), 0, 36) for i in range(n)]
    gc.collect()                               # they are old now
    for i, node in enumerate(nodes):
        node.next = [i, str(i)]                # a young object in an old, moved instance
        node.n35 = (i, [i])
        node.fresh = {'k': i}                  # and in a slot it did not have
    return nodes


nodes = chain(60 if STRESS else 400)
junk = [[j] for j in range(20000 // (10 if STRESS else 1))]
junk = None
gc.collect()
for i, node in enumerate(nodes):
    assert node.next == [i, str(i)] and node.n35 == (i, [i]) and node.fresh == {'k': i}
    assert node.v == i and node.n0 == 0 and node.n34 == 34
gc.collect()
gc.collect()
for i, node in enumerate(nodes):
    assert node.next == [i, str(i)] and node.n35 == (i, [i]) and node.fresh == {'k': i}
nodes = None
gc.collect()

# --- what an instance costs -----------------------------------------------------
# Sixteen bytes and its fields: the header and the shape. (What a major
# collection left alive, in bytes, with and without a list of instances.)
if STATS and 'live_bytes' in gc.stats() and not STRESS:
    class Two:
        def __init__(self, a, b):
            self.a = a
            self.b = b

    class Empty:
        pass

    def live(cls, n, *args):
        warm = [cls(*args) for _ in range(16)]   # past the first instances, which get more room
        objs = [None] * n
        gc.collect()
        before = gc.stats()['live_bytes']
        for i in range(n):
            objs[i] = cls(*args)
        gc.collect()
        return (gc.stats()['live_bytes'] - before) / n

    two = live(Two, 20000, 1, 2)
    assert 47.9 < two < 48.5, two                # 8 + 8 + 2 * 16
    empty = live(Empty, 20000)
    assert 15.9 < empty < 16.5, empty            # 8 + 8

print('ok')
