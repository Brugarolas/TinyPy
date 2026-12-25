"""`object.name = value` in compiled loops.

A store to an attribute the instance already has runs in the loop's native
code next to the reads: no helper, one check of the object for all its fields.
What it does must not change: the value read back through any name of the
object, other objects of the class left alone, setters and `__setattr__`
still run, a class or a shape that changes under the loop, the garbage
collector seeing every reference stored.
"""
import gc


class Body:
    def __init__(self, x, y, vx, vy, mass):
        self.x = x
        self.y = y
        self.vx = vx
        self.vy = vy
        self.mass = mass


def advance(bodies, n, dt):
    for i in range(n):
        bi = bodies[i]
        bix = bi.x
        biy = bi.y
        bivx = bi.vx
        bivy = bi.vy
        bim = bi.mass
        for j in range(i + 1, n):
            bj = bodies[j]
            dx = bix - bj.x
            dy = biy - bj.y
            d2 = dx * dx + dy * dy
            mag = dt / (d2 * d2 ** 0.5)
            bm = bj.mass * mag
            bivx = bivx - dx * bm
            bivy = bivy - dy * bm
            bm = bim * mag
            bj.vx = bj.vx + dx * bm
            bj.vy = bj.vy + dy * bm
        bi.vx = bivx
        bi.vy = bivy
        bi.x = bix + dt * bivx
        bi.y = biy + dt * bivy


def advance_plain(state, n, dt):
    """The same steps over lists [x, y, vx, vy, mass]."""
    for i in range(n):
        bi = state[i]
        for j in range(i + 1, n):
            bj = state[j]
            dx = bi[0] - bj[0]
            dy = bi[1] - bj[1]
            d2 = dx * dx + dy * dy
            mag = dt / (d2 * d2 ** 0.5)
            bm = bj[4] * mag
            bi[2] = bi[2] - dx * bm
            bi[3] = bi[3] - dy * bm
            bm = bi[4] * mag
            bj[2] = bj[2] + dx * bm
            bj[3] = bj[3] + dy * bm
        bi[0] = bi[0] + dt * bi[2]
        bi[1] = bi[1] + dt * bi[3]


START = [[0.0, 0.0, 0.0, 0.0, 39.0], [4.8, -1.1, 0.6, 2.8, 0.03], [8.3, 4.1, -1.0, 1.8, 0.01],
         [12.9, -15.1, 1.1, 0.8, 0.002], [15.4, -25.9, 0.9, 0.6, 0.002]]
bodies = [Body(*row) for row in START]
state = [list(row) for row in START]
for _ in range(400):
    advance(bodies, 5, 0.01)
    advance_plain(state, 5, 0.01)
for b, row in zip(bodies, state):
    assert [b.x, b.y, b.vx, b.vy, b.mass] == row, (b.x, b.y, b.vx, b.vy, row)


# ---- counters: read, write and read again through one name
class Counter:
    def __init__(self):
        self.n = 0
        self.total = 0.0
        self.flag = False
        self.last = None


def count(c, xs):
    for x in xs:
        c.n = c.n + 1
        c.total = c.total + x
        c.flag = x > 2.5
        c.last = x
        if c.n != c.n:
            return -1
    return c.n


c = Counter()
xs = [float(i % 7) for i in range(5000)]
for _ in range(4):
    assert count(c, xs) == c.n
assert c.n == 20000 and c.total == 4 * sum(xs) and c.flag is False and c.last == xs[-1]


# ---- two names of one object, and other objects of the class
def alias(a, b, n):
    s = 0
    for i in range(n):
        a.n = i
        b.n = b.n + 1      # b is a: the store through `a` is read here
        s = s + a.n        # ...and this one sees b's
    return s


a = Counter()
assert alias(a, a, 6000) == sum(i + 1 for i in range(6000))
assert a.n == 6000
a, b = Counter(), Counter()
assert alias(a, b, 6000) == sum(range(6000))
assert (a.n, b.n) == (5999, 6000)


class Pair:
    def __init__(self):
        self.n = 0
        self.m = 0


def two_fields(p, q, n):
    s = 0
    for i in range(n):
        p.n = i
        q.m = i * 2        # another slot of (maybe) the same object
        s = s + p.n + q.m + p.m
    return s


p = Pair()
assert two_fields(p, p, 5000) == sum(i + 4 * i for i in range(5000))
p, q = Pair(), Pair()
assert two_fields(p, q, 5000) == sum(3 * i for i in range(5000))


# ---- objects from a list: each iteration another instance, one check each
class Cell:
    def __init__(self, v):
        self.v = v
        self.w = 0.0
        self.hits = 0


def sweep(cells, k):
    for c in cells:
        c.w = c.v * k
        c.hits = c.hits + 1
        c.v = c.v + c.w


cells = [Cell(float(i)) for i in range(3000)]
for _ in range(5):
    sweep(cells, 0.5)
assert all(c.hits == 5 for c in cells)
assert [c.v for c in cells[:4]] == [0.0, 1.5 ** 5, 2 * 1.5 ** 5, 3 * 1.5 ** 5]
assert cells[2999].w == 2999 * 1.5 ** 4 * 0.5


# ---- a field changes type under the loop (int -> float -> bigger int -> str)
def retype(c, values):
    out = 0
    for v in values:
        c.last = v
        c.n = c.n + 1
        if c.last is v:
            out += 1
    return out


c = Counter()
vals = [1] * 3000 + [2.5] * 3000 + [10 ** 30] * 10 + ['s'] * 10 + [None] * 10 + [3] * 3000
assert retype(c, vals) == len(vals)
assert c.n == len(vals) and c.last == 3


def grow(c, n):
    for i in range(n):
        c.n = c.n * 3 + 1          # leaves the small ints on the way
    return c.n


c = Counter()
assert grow(c, 60) == (3 ** 60 - 1) // 2
c = Counter()
for _ in range(300):
    c.n = 0
    assert grow(c, 20) == (3 ** 20 - 1) // 2


# ---- an exit after a store must not run the store twice
def exit_after_store(c, xs):
    t = 0
    for x in xs:
        c.n = c.n + 1
        t = t + x * 2      # x turns into a float, then a str: the loop leaves here
    return t


c = Counter()
assert exit_after_store(c, [1] * 4000 + [1.5] * 4000) == 8000 + 12000.0
assert c.n == 8000
c = Counter()
try:
    exit_after_store(c, [1] * 4000 + ['ab'])
    raise AssertionError('int + str')
except TypeError:
    pass
assert c.n == 4001


# ---- setters, __setattr__ and classes that change
class Guarded:
    def __init__(self):
        self._v = 0
        self.sets = 0

    @property
    def v(self):
        return self._v

    @v.setter
    def v(self, value):
        self.sets += 1
        self._v = value * 2


def set_v(o, n):
    for i in range(n):
        o.v = i
    return o.v


g = Guarded()
assert set_v(g, 5000) == 9998 and g.sets == 5000


class Logged:
    def __init__(self):
        object.__setattr__(self, 'log', 0)
        object.__setattr__(self, 'v', 0)

    def __setattr__(self, name, value):
        object.__setattr__(self, 'log', self.log + 1)
        object.__setattr__(self, name, value)


o = Logged()
assert set_v(o, 5000) == 4999 and o.log == 5000


class Plain:
    def __init__(self):
        self.v = 0
        self.seen = 0


def late_property(o, n):
    for i in range(n):
        o.v = i
        if i == n // 2:
            install(type(o))
    return o.v


def install(cls):
    def setter(self, value):
        self.seen += 1
        self.__dict__['v'] = -value
    cls.v = property(lambda self: self.__dict__['v'], setter)


o = Plain()
for _ in range(3):
    assert set_v(o, 3000) == 2999
n = 4000
assert late_property(o, n) == -(n - 1)
assert o.seen == n - 1 - n // 2
assert set_v(o, 3000) == -2999


class Shifty:
    def __init__(self):
        self.a = 0
        self.b = 0


def reshape(objs, n):
    t = 0
    for i in range(n):
        o = objs[i % len(objs)]
        o.b = o.b + 1
        t += o.b
    return t


plain = [Shifty() for _ in range(4)]
assert reshape(plain, 4000) == 4 * sum(range(1, 1001))
other = Shifty()
other.extra = 1            # another shape
del other.a                # ...and another
mixed = [Shifty(), other, Shifty()]
assert reshape(mixed, 3000) == 3 * sum(range(1, 1001))
assert other.b == 1000 and other.extra == 1 and not hasattr(other, 'a')


class Sub(Shifty):
    @property
    def b(self):
        return self.__dict__.get('b', 0)

    @b.setter
    def b(self, value):
        self.__dict__['b'] = value + 10


s = Sub.__new__(Sub)
s.__dict__['a'] = 0
objs = [Shifty(), s]
t = reshape(objs, 2000)
assert objs[0].b == 1000 and s.b == 11000, (objs[0].b, s.b)


def new_attribute(objs):
    for o in objs:
        o.fresh = 1        # a new attribute on each: no slot yet
        o.fresh = o.fresh + 1
    return sum(o.fresh for o in objs)


assert new_attribute([Shifty() for _ in range(3000)]) == 6000


# ---- references stored into old objects must survive collections
class Node:
    def __init__(self, i):
        self.i = i
        self.next = None
        self.payload = None


def link(nodes):
    prev = None
    for n in nodes:
        n.next = prev
        n.payload = [n.i, str(n.i)]    # a young object into an old one
        prev = n
    return prev


nodes = [Node(i) for i in range(2000)]
gc.collect()                           # the nodes are old now
gc.collect()
for _ in range(3):
    head = link(nodes)
    junk = [[j] for j in range(3000)]  # young garbage: minor collections
    del junk
gc.collect()
count_, n = 0, head
while n is not None:
    assert n.payload == [n.i, str(n.i)]
    count_ += 1
    n = n.next
assert count_ == 2000 and head.i == 1999


def churn(holder, n):
    for i in range(n):
        holder.payload = [i, i + 1, [i]]
    return holder.payload


holder = Node(0)
gc.collect()
for _ in range(4):
    assert churn(holder, 6000) == [5999, 6000, [5999]]


# ---- instances made in the loop, then written
class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def fresh_then_store(n):
    t = 0.0
    for i in range(n):
        v = Vec(i * 1.0, 2.0)
        v.x = v.x + v.y
        v.y = v.x * 2.0
        t += v.x + v.y
    return t


assert fresh_then_store(4000) == sum((i + 2.0) * 3.0 for i in range(4000))


def carried_and_aliased(n):
    v = Vec(0.0, 1.0)
    box = [v]
    t = 0.0
    for i in range(n):
        w = box[0]
        w.x = w.x + 1.0            # through another name of v
        t += v.x                   # must see it
        v = Vec(v.x, v.y + 1.0)    # a new v every iteration
        box[0] = v
    return t, v.x, v.y


assert carried_and_aliased(5000) == (sum(float(i + 1) for i in range(5000)), 5000.0, 5001.0)


# ---- stores inside loops that iterate without iterator objects
class Acc:
    def __init__(self):
        self.total = 0
        self.weighted = 0.0
        self.count = 0


def tally(acc, rows, weights):
    for row in rows:
        for i, x in enumerate(row):
            acc.total = acc.total + x * i
        for x, w in zip(row, weights):
            acc.weighted = acc.weighted + x * w
        for i, (x, w) in enumerate(zip(row, weights)):
            acc.count = acc.count + 1
    return acc.total


rows = [[r + c for c in range(8)] for r in range(1500)]
weights = [0.5, 1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5]
acc = Acc()
expected_total = sum((r + c) * c for r in range(1500) for c in range(8))
expected_weighted = 0.0
for r in range(1500):
    for c in range(8):
        expected_weighted = expected_weighted + (r + c) * weights[c]
assert tally(acc, rows, weights) == expected_total
assert acc.weighted == expected_weighted and acc.count == 12000


# ---- a global instance, and a store whose value is the loop's own object
STATE = Acc()


def bump_global(n):
    for i in range(n):
        STATE.count = STATE.count + 2
        STATE.total = i
    return STATE.count


assert bump_global(5000) == 10000 and STATE.total == 4999


def global_refs(n):
    for i in range(n):
        STATE.total = [i, [i + 1]]      # a young object into the (old) global instance
        STATE.weighted = STATE.total
    return STATE.total


gc.collect()
for _ in range(3):
    assert global_refs(6000) == [5999, [6000]]
    assert STATE.weighted is STATE.total


def global_item_refs(items):
    for i in range(len(items)):
        STATE.total = items[i]          # copied from the list, no number
        STATE.weighted = STATE.total
    return STATE.total


for _ in range(4):
    items = [[i, str(i)] for i in range(4000)]
    last = global_item_refs(items)
    del items
    junk = [[j] for j in range(4000)]
    del junk
    assert last == [3999, '3999'] and STATE.weighted is last and STATE.total is last


def self_reference(nodes):
    for n in nodes:
        n.next = n
        n.payload = n.next
    return nodes[-1].payload is nodes[-1]


assert self_reference([Node(i) for i in range(3000)])

