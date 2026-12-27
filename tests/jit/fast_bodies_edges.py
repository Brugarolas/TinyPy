"""Functions that call themselves (fast bodies in the JIT), second file: what changes under a running
recursion that the first file does not cover: __bool__ / __len__ / __ne__ given to the class half way,
try and finally around the calls, keyword arguments, values of other kinds, the recursion limit reached
many times and lowered."""
import sys

class N:
    def __init__(self, v, l, r):
        self.v = v
        self.l = l
        self.r = r
        self.h = None

    def total(self):
        if self.l and self.r:
            return self.l.total() + self.r.total() + 1
        return self.v

    def guarded(self):
        try:
            if self.l and self.r:
                return self.l.guarded() + self.r.guarded()
            return 10 // self.v
        except ZeroDivisionError:
            return -1000

    def fin(self, log):
        try:
            if self.l and self.r:
                return self.l.fin(log) + self.r.fin(log)
            return 10 // self.v
        finally:
            log.append(self.v)

    def kw(self, k=1):
        if self.l and self.r:
            return self.l.kw(k=k + 1) + self.r.kw(k + 1)
        return k

    def mixed(self):
        if self.l and self.r:
            a = self.l.mixed()
            b = self.r.mixed()
            if a is None or b is None:
                return None
            return a + b
        return self.v

    def eqs(self):
        if self.h != None:
            return 1
        if self.l and self.r:
            return self.l.eqs() + self.r.eqs()
        return 0


def build(d, leaf):
    if d > 0:
        return N(3, build(d - 1, leaf), build(d - 1, leaf))
    return N(leaf, None, None)


def leaves(t):
    out, st = [], [t]
    while st:
        n = st.pop()
        if n.l and n.r:
            st.append(n.r); st.append(n.l)
        else:
            out.append(n)
    return out


# warm
for _ in range(300):
    t = build(6, 1)
    assert t.total() == 64 + 63
    assert t.guarded() == 640
    assert t.kw() == 64 * 7
    assert t.mixed() == 64
    assert t.eqs() == 0
    lg = []
    assert t.fin(lg) == 640 and len(lg) == 127

# 1. __bool__ added to the class half way down
t = build(8, 1)
ls = leaves(t)
calls = []
class Flip:
    def __init__(self): self.n = 0
flip = Flip()
def nb(self):
    flip.n += 1
    return flip.n % 5 != 0
assert t.total() == 511
N.__bool__ = nb
assert (t.total(), flip.n) == (135, 112)
del N.__bool__
assert t.total() == 511
N.__len__ = lambda self: 0 if self.v == 7 else 1
ls[5].v = 7; ls[100].v = 7
assert t.total() == 511
del N.__len__
assert t.total() == 523

# 2. exceptions in try bodies
ls[17].v = 0
assert t.guarded() == 1532
lg = []
try:
    t.fin(lg)
except ZeroDivisionError as e:
    assert len(lg) == 41 and lg[:12] == [1, 1, 3, 1, 1, 3, 3, 1, 7, 3, 1, 1]
else:
    assert False
ls[17].v = 1

# 3. values of other kinds
ls[3].v = 2.5
assert (t.total(), t.mixed()) == (524.5, 269.5)
ls[3].v = 'x'
try:
    t.total()
    assert False
except TypeError:
    pass
ls[3].v = None
assert t.mixed() is None
ls[3].v = 10 ** 30
assert (t.total(), t.mixed()) == (10 ** 30 + 522, 10 ** 30 + 267)
ls[3].v = 1

# 4. __ne__ on the hash
class H:
    def __init__(self): self.n = 0
    def __ne__(self, o):
        self.n += 1
        return self.n % 2 == 0
    def __eq__(self, o):
        return False
hh = H()
for n in ls[:40]: n.h = hh
assert (t.eqs(), hh.n) == (20, 40)
for n in ls[:40]: n.h = None

# 5. the recursion limit, many times; the depth counter must come back
def chain(d):
    n = N(1, None, None)
    for _ in range(d):
        n = N(3, n, N(1, None, None))
    return n
deep = chain(5000)
hits = 0
for i in range(50):
    try:
        deep.total()
    except RecursionError:
        hits += 1
assert hits == 50
lim = sys.getrecursionlimit()
ok = chain(lim - 60)
assert ok.total() == 2 * (lim - 60) + 1
sys.setrecursionlimit(200)
try:
    ok.total()
    assert False
except RecursionError:
    pass
sys.setrecursionlimit(lim)
assert ok.total() == 2 * (lim - 60) + 1

# 6. kw
assert (t.kw(), t.kw(k=3), t.kw(5)) == (2304, 2816, 3328)
print('ok')
