"""A fast body (a function's code without a frame, for calls from machine code)
keeps its heap writes pending until it returns, each value where the body
computed it: a scratch register as likely as not. A construction in line uses
those registers, and the allocator it calls when the block it takes objects
from is used up (once every few hundred objects) keeps none of them. A
method that wrote a field and then built an object (`self.n += 1` and
`return Vec(...)`) wrote, every such time, whatever was left in the register:
n was 0 again. Since 0.8.0. The pending writes happen before the
construction now (as before a call), and a field the body remembers as a
number is read again after it.

The values are CPython's."""
class Vec:
    def __init__(self, v):
        self.v = v
        self.adds = 1000
    def __add__(self, other):
        self.adds += 7
        return Vec(self.v + other.v)

class Two:
    def __init__(self, a, b):
        self.a = a
        self.b = b
        self.c = 5
    def step(self, k):
        self.a = self.a + k                 # two writes pending: two values in scratch registers
        self.b = self.b + k * 2
        return Two(self.a, self.b)

class Half:
    def __init__(self, x):
        self.x = x
        self.n = 0.5
    def grow(self, d):
        self.n = self.n + d                 # a float
        return Half(self.x + self.n)

class Again:
    def __init__(self, x):
        self.x = x
        self.n = 1
    def bump(self, d):
        self.n = self.n + d                 # read again after the construction: the body remembers the field
        other = Again(self.x + d)
        return self.n + other.x + other.n

class Keeps:
    def __init__(self, x):
        self.x = x
        self.tag = None
    def read(self, d):
        a = self.x + d                      # a field read, kept as a number, used after the construction
        other = Keeps(a)
        return self.x * 3 + other.x - a

class Slot:
    def __init__(self, x):
        self.x = x
    def put(self, xs, d):
        xs[0] = xs[0] + d                   # a list write pending
        return Slot(self.x + xs[0])

class Again2:
    def __init__(self, x):
        self.x = x
        self.n = 1
    def bump(self, d):
        self.n = self.n + d                 # written, and remembered as a number
        other = Again2(self.x + d)
        other.x = other.x + self.n          # read again after the construction
        return other

class Keeps2:
    def __init__(self, x):
        self.x = x
        self.y = 2
    def read(self, d):
        a = self.x + d                      # a field read, kept as a number
        other = Keeps2(a)
        other.y = self.x * 3 + a            # the same field again: what the body remembers
        return other

class Pair:
    def __init__(self, a, b):
        self.a = a
        self.b = b
    def both(self, d):
        p = self.a + d
        q = self.b + d
        r = self.a * self.b
        other = Pair(p, q)
        other.a = other.a + self.a + self.b + r
        return other

def use_again2(o, d):
    return o.bump(d).x

def use_keeps2(o, d):
    return o.read(d).y

def use_pair(o, d):
    return o.both(d).a

def use_add(o):
    w = o + o
    return w.v + w.adds

def use_two(o, k):
    return o.step(k).c

def use_half(o, d):
    return o.grow(d).n

def use_again(o, d):
    return o.bump(d)

def use_keeps(o, d):
    return o.read(d)

def use_slot(o, xs, d):
    return o.put(xs, d).x

def drive(n):
    out = []
    v = Vec(3); t = Two(1, 2); h = Half(0.25); g = Again(4); k = Keeps(6); s = Slot(2); xs = [1, 2]
    acc = 0
    for i in range(n):                      # enough objects for the allocator to be called many times
        acc += use_add(v)
        acc += use_two(t, 1)
        acc += use_again(g, 1)
        acc += use_keeps(k, 2)
        acc += use_slot(s, xs, 1)
    out.append((acc, v.adds, v.v, t.a, t.b, g.n, g.x, k.x, xs[0], s.x))
    g2 = Again2(4); k2 = Keeps2(6); p2 = Pair(3, 5)
    acc = 0
    for i in range(n):
        acc += use_again2(g2, 1)
        acc += use_keeps2(k2, 2)
        acc += use_pair(p2, 1)
    out.append((acc, g2.n, g2.x, k2.x, p2.a))
    f = 0.0
    for i in range(n):
        f += use_half(h, 0.5)
    out.append((f, h.n, h.x))
    fv = Vec(1.5)
    for i in range(n):
        f += use_add(fv)
    out.append((f, fv.adds, fv.v))
    return out

EXPECTED = [(42240000, 43000, 3, 6001, 12002, 6001, 4, 6, 6001, 2), (18357000, 6001, 4, 6, 3), (3000.0, 3000.5, 0.25), (6021000.0, 43000, 1.5)]

got = drive(6000)
assert got == EXPECTED, got

print('ok')
