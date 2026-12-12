# Objects native regions keep virtual (never allocated) and carry across loop
# iterations: whatever leaves the region sees exactly the objects the program
# made, with the right identity.
import gc


class V:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def __add__(self, other):
        return V(self.x + other.x, self.y + other.y)

    def __truediv__(self, other):
        return V(self.x / other.x, self.y / other.y)


# Carried across iterations (module global and function local).
x = V(0, 0)
for i in range(100000):
    x = x + V(1, 2)
assert (x.x, x.y) == (100000, 200000)


def accumulate(n):
    acc = V(0, 0)
    for i in range(n):
        acc = acc + V(i, 1)
    return acc


for _ in range(10):
    r = accumulate(5000)
    assert (r.x, r.y) == (sum(range(5000)), 5000)

# The original object survives when the loop never replaces it.
orig = V(7, 8)
x = orig
for i in range(0):
    x = x + V(1, 1)
assert x is orig


def maybe_replace(v, n, limit):
    for i in range(n):
        if i >= limit:
            v = v + V(1, 1)
    return v


start = V(1, 1)
for _ in range(20):
    assert maybe_replace(start, 1000, 2000) is start
assert maybe_replace(start, 1000, 500).x == 501

# Aliases: one object, every name.
a = V(0, 0)
b = None
for i in range(50000):
    a = a + V(1, 1)
    b = a
assert a is b and a.x == 50000

# Mutated through a call while carried; collections in between.
def touch(v, i):
    if i % 1000 == 0:
        v.y = -1
        gc.collect()


m = V(0, 0)
for i in range(20000):
    m = m + V(1, 0)
    touch(m, i)
assert m.x == 20000 and m.y == -1

# Escaping objects stay distinct.
keep = []
p = V(0, 0)
for i in range(3000):
    p = p + V(1, 1)
    if i % 100 == 0:
        keep.append(p)
assert [k.x for k in keep] == list(range(1, 3001, 100))
assert len(set([id(k) for k in keep])) == 30

# Overflow inside the inlined dunder: the interpreter finishes with big ints.
big = V(2 ** 62, 0)
step = V(2 ** 61, 1)
for i in range(4):
    big = big + step
assert big.x == 2 ** 62 + 4 * 2 ** 61 and big.y == 4

# Division by zero while an object is virtual.
q = V(1.0, 1.0)
try:
    for i in range(10000):
        q = q + V(1.0, 1.0)
        if i == 9000:
            q = q / V(0.0, 1.0)
    assert False
except ZeroDivisionError:
    pass
assert q.x == 9002.0

# Field types changing under a running loop (from a call).
s = V(0, 0)
inc = V(1, 1)


def retype(i):
    global inc
    if i == 5000:
        inc = V(0.5, 1)


for i in range(10000):
    s = s + inc
    retype(i)
assert s.x == 5001 + 4999 * 0.5 and s.y == 10000

# Classes changed while objects are virtual.
def add2(self, other):
    return V(self.x + other.x * 2, self.y)


t = V(0, 0)
for i in range(10000):
    t = t + V(1, 1)
    if i == 5000:
        V.__add__ = add2
assert t.x == 5001 + 4999 * 2 and t.y == 5001


def init3(self, x, y):
    self.x = x * 3
    self.y = y


def add1(self, other):
    return V(self.x + other.x, self.y + other.y)


V.__add__ = add1
u = V(0, 0)
for i in range(10000):
    u = u + V(1, 1)
    if i == 9990:
        V.__init__ = init3
expect = 9991
for i in range(9):
    expect = (expect + 3) * 3
assert u.x == expect and u.y == 10000

print("region_virtuals ok")
