"""Constructions in fast bodies (the JIT's frameless routines, ENGINE_STATE.md "Fast bodies"), where the plan of
__init__ is checked only through the type version, tracing and the recursion depth only after a call, and an argument's
type against the field's node at compile time when the body knows it. While the recursion runs: __init__, __new__
or a property of a field's name given to the class; the recursion limit met at a construction (where an __init__
that is called meets it too); a field that holds another type; two and three classes that inherit one __init__,
constructed in turn; tracing switched on (last: it stays on).
Results of sections 1 to 4 are CPython's (the body run there once, the list below printed)."""
import sys

OUT = []
ROUNDS = 40


def sig(root):
    # the tree, walked with a stack (nothing here is code under test)
    n = 0
    total = 0
    marks = 0
    names = {}
    st = [root]
    while st:
        x = st.pop()
        n += 1
        v = x.value
        if v is not None:
            total += v
        if 'marker' in x.__dict__:
            marks += x.__dict__['marker']
        names[type(x).__name__] = names.get(type(x).__name__, 0) + 1
        if x.left is not None:
            st.append(x.left)
        if x.right is not None:
            st.append(x.right)
    return (n, total, marks, sorted(names.items()))


def nothing():
    pass


def init_scaled(self, value, left, right):
    self.value = None if value is None else value * 100
    self.left = left
    self.right = right
    self.hash = None


def init_planned(self, value, left, right):
    # another __init__ that is itself a plan (it stores arguments and constants only)
    self.value = 7
    self.left = left
    self.right = right
    self.hash = None


def new_marked(cls, *args):
    o = object.__new__(cls)
    o.marker = 1
    return o


def prop_get(self):
    # (a node made before the property was there has its value in its own namespace, shadowed now)
    d = self.__dict__
    return d['_value'] if '_value' in d else d['value']


def prop_set(self, v):
    self._value = None if v is None else v + 1000


# ---- 1. the class changes while the recursion runs (merkletrees' make): __init__ replaced by one that is not a plan
# or by another plan, a property given to a field's name, a __new__ given to the class. At the leaf numbered k (left
# to right) the recursion calls the change: the activations above it are frameless, half done.

class SNode0:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make0(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode0(None, make0(d, k, hook), make0(d, k - half, hook))
    if k == 0:
        hook()
    return SNode0(1, None, None)


init0 = SNode0.__init__


def change0():
    SNode0.__init__ = init_scaled


def restore0():
    SNode0.__init__ = init0


for _ in range(ROUNDS):
    make0(6, -1, nothing)
OUT.append(('init', 0, sig(make0(6, -1, nothing))))
OUT.append(('init', 0, sig(make0(6, 0, change0))))
for _ in range(3):
    OUT.append(('init', 0, 'changed', sig(make0(6, -1, nothing))))
restore0()
for _ in range(ROUNDS):
    make0(6, -1, nothing)
OUT.append(('init', 0, 'restored', sig(make0(6, -1, nothing))))

class SNode1:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make1(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode1(None, make1(d, k, hook), make1(d, k - half, hook))
    if k == 0:
        hook()
    return SNode1(1, None, None)


init1 = SNode1.__init__


def change1():
    SNode1.__init__ = init_scaled


def restore1():
    SNode1.__init__ = init1


for _ in range(ROUNDS):
    make1(6, -1, nothing)
OUT.append(('init', 21, sig(make1(6, -1, nothing))))
OUT.append(('init', 21, sig(make1(6, 21, change1))))
for _ in range(3):
    OUT.append(('init', 21, 'changed', sig(make1(6, -1, nothing))))
restore1()
for _ in range(ROUNDS):
    make1(6, -1, nothing)
OUT.append(('init', 21, 'restored', sig(make1(6, -1, nothing))))

class SNode2:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make2(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode2(None, make2(d, k, hook), make2(d, k - half, hook))
    if k == 0:
        hook()
    return SNode2(1, None, None)


init2 = SNode2.__init__


def change2():
    SNode2.__init__ = init_scaled


def restore2():
    SNode2.__init__ = init2


for _ in range(ROUNDS):
    make2(6, -1, nothing)
OUT.append(('init', 63, sig(make2(6, -1, nothing))))
OUT.append(('init', 63, sig(make2(6, 63, change2))))
for _ in range(3):
    OUT.append(('init', 63, 'changed', sig(make2(6, -1, nothing))))
restore2()
for _ in range(ROUNDS):
    make2(6, -1, nothing)
OUT.append(('init', 63, 'restored', sig(make2(6, -1, nothing))))

class SNode3:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make3(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode3(None, make3(d, k, hook), make3(d, k - half, hook))
    if k == 0:
        hook()
    return SNode3(1, None, None)


init3 = SNode3.__init__


def change3():
    SNode3.__init__ = init_planned


def restore3():
    SNode3.__init__ = init3


for _ in range(ROUNDS):
    make3(6, -1, nothing)
OUT.append(('init_planned', 0, sig(make3(6, -1, nothing))))
OUT.append(('init_planned', 0, sig(make3(6, 0, change3))))
for _ in range(3):
    OUT.append(('init_planned', 0, 'changed', sig(make3(6, -1, nothing))))
restore3()
for _ in range(ROUNDS):
    make3(6, -1, nothing)
OUT.append(('init_planned', 0, 'restored', sig(make3(6, -1, nothing))))

class SNode4:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make4(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode4(None, make4(d, k, hook), make4(d, k - half, hook))
    if k == 0:
        hook()
    return SNode4(1, None, None)


init4 = SNode4.__init__


def change4():
    SNode4.__init__ = init_planned


def restore4():
    SNode4.__init__ = init4


for _ in range(ROUNDS):
    make4(6, -1, nothing)
OUT.append(('init_planned', 21, sig(make4(6, -1, nothing))))
OUT.append(('init_planned', 21, sig(make4(6, 21, change4))))
for _ in range(3):
    OUT.append(('init_planned', 21, 'changed', sig(make4(6, -1, nothing))))
restore4()
for _ in range(ROUNDS):
    make4(6, -1, nothing)
OUT.append(('init_planned', 21, 'restored', sig(make4(6, -1, nothing))))

class SNode5:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make5(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode5(None, make5(d, k, hook), make5(d, k - half, hook))
    if k == 0:
        hook()
    return SNode5(1, None, None)


init5 = SNode5.__init__


def change5():
    SNode5.__init__ = init_planned


def restore5():
    SNode5.__init__ = init5


for _ in range(ROUNDS):
    make5(6, -1, nothing)
OUT.append(('init_planned', 63, sig(make5(6, -1, nothing))))
OUT.append(('init_planned', 63, sig(make5(6, 63, change5))))
for _ in range(3):
    OUT.append(('init_planned', 63, 'changed', sig(make5(6, -1, nothing))))
restore5()
for _ in range(ROUNDS):
    make5(6, -1, nothing)
OUT.append(('init_planned', 63, 'restored', sig(make5(6, -1, nothing))))

class SNode6:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make6(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode6(None, make6(d, k, hook), make6(d, k - half, hook))
    if k == 0:
        hook()
    return SNode6(1, None, None)


init6 = SNode6.__init__


def change6():
    SNode6.value = property(prop_get, prop_set)


def restore6():
    del SNode6.value


for _ in range(ROUNDS):
    make6(6, -1, nothing)
OUT.append(('property', 0, sig(make6(6, -1, nothing))))
OUT.append(('property', 0, sig(make6(6, 0, change6))))
for _ in range(3):
    OUT.append(('property', 0, 'changed', sig(make6(6, -1, nothing))))
restore6()
for _ in range(ROUNDS):
    make6(6, -1, nothing)
OUT.append(('property', 0, 'restored', sig(make6(6, -1, nothing))))

class SNode7:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make7(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode7(None, make7(d, k, hook), make7(d, k - half, hook))
    if k == 0:
        hook()
    return SNode7(1, None, None)


init7 = SNode7.__init__


def change7():
    SNode7.value = property(prop_get, prop_set)


def restore7():
    del SNode7.value


for _ in range(ROUNDS):
    make7(6, -1, nothing)
OUT.append(('property', 21, sig(make7(6, -1, nothing))))
OUT.append(('property', 21, sig(make7(6, 21, change7))))
for _ in range(3):
    OUT.append(('property', 21, 'changed', sig(make7(6, -1, nothing))))
restore7()
for _ in range(ROUNDS):
    make7(6, -1, nothing)
OUT.append(('property', 21, 'restored', sig(make7(6, -1, nothing))))

class SNode8:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make8(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode8(None, make8(d, k, hook), make8(d, k - half, hook))
    if k == 0:
        hook()
    return SNode8(1, None, None)


init8 = SNode8.__init__


def change8():
    SNode8.value = property(prop_get, prop_set)


def restore8():
    del SNode8.value


for _ in range(ROUNDS):
    make8(6, -1, nothing)
OUT.append(('property', 63, sig(make8(6, -1, nothing))))
OUT.append(('property', 63, sig(make8(6, 63, change8))))
for _ in range(3):
    OUT.append(('property', 63, 'changed', sig(make8(6, -1, nothing))))
restore8()
for _ in range(ROUNDS):
    make8(6, -1, nothing)
OUT.append(('property', 63, 'restored', sig(make8(6, -1, nothing))))

class SNode9:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make9(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode9(None, make9(d, k, hook), make9(d, k - half, hook))
    if k == 0:
        hook()
    return SNode9(1, None, None)


init9 = SNode9.__init__


def change9():
    SNode9.__new__ = staticmethod(new_marked)


def restore9():
    pass


for _ in range(ROUNDS):
    make9(6, -1, nothing)
OUT.append(('new', 0, sig(make9(6, -1, nothing))))
OUT.append(('new', 0, sig(make9(6, 0, change9))))
for _ in range(3):
    OUT.append(('new', 0, 'changed', sig(make9(6, -1, nothing))))
restore9()
for _ in range(ROUNDS):
    make9(6, -1, nothing)
OUT.append(('new', 0, 'restored', sig(make9(6, -1, nothing))))

class SNode10:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make10(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode10(None, make10(d, k, hook), make10(d, k - half, hook))
    if k == 0:
        hook()
    return SNode10(1, None, None)


init10 = SNode10.__init__


def change10():
    SNode10.__new__ = staticmethod(new_marked)


def restore10():
    pass


for _ in range(ROUNDS):
    make10(6, -1, nothing)
OUT.append(('new', 21, sig(make10(6, -1, nothing))))
OUT.append(('new', 21, sig(make10(6, 21, change10))))
for _ in range(3):
    OUT.append(('new', 21, 'changed', sig(make10(6, -1, nothing))))
restore10()
for _ in range(ROUNDS):
    make10(6, -1, nothing)
OUT.append(('new', 21, 'restored', sig(make10(6, -1, nothing))))

class SNode11:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None


def make11(d, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return SNode11(None, make11(d, k, hook), make11(d, k - half, hook))
    if k == 0:
        hook()
    return SNode11(1, None, None)


init11 = SNode11.__init__


def change11():
    SNode11.__new__ = staticmethod(new_marked)


def restore11():
    pass


for _ in range(ROUNDS):
    make11(6, -1, nothing)
OUT.append(('new', 63, sig(make11(6, -1, nothing))))
OUT.append(('new', 63, sig(make11(6, 63, change11))))
for _ in range(3):
    OUT.append(('new', 63, 'changed', sig(make11(6, -1, nothing))))
restore11()
for _ in range(ROUNDS):
    make11(6, -1, nothing)
OUT.append(('new', 63, 'restored', sig(make11(6, -1, nothing))))


# ---- 2. the recursion limit met where a construction is made, as an __init__ that is called meets it
class RNode:
    def __init__(self, v, nxt):
        self.v = v
        self.nxt = nxt


class RNodeCalled:
    # the same, but not a plan: its __init__ is called
    def __init__(self, v, nxt):
        self.v = v + 0
        self.nxt = nxt


class Chains:
    def __init__(self):
        self.zero = 0

    def chain(self, n):
        # the construction comes before any call of the body's own
        if n == 0:
            return RNode(self.zero, None)
        return self.chain(n - 1)

    def chain_called(self, n):
        if n == 0:
            return RNodeCalled(self.zero, None)
        return self.chain_called(n - 1)

    def chain_after(self, n):
        # a construction after the call, at every level
        if n == 0:
            return RNode(self.zero, None)
        return RNode(n, self.chain_after(n - 1))

    def chain_after_called(self, n):
        if n == 0:
            return RNodeCalled(self.zero, None)
        return RNodeCalled(n, self.chain_after_called(n - 1))


def first_failing(f, lo, hi):
    for n in range(lo, hi):
        try:
            f(n)
        except RecursionError:
            return n
    return None


ch = Chains()
for _ in range(ROUNDS):
    ch.chain(30)
    ch.chain_called(30)
    ch.chain_after(30)
    ch.chain_after_called(30)
for new_limit in (sys.getrecursionlimit(), sys.getrecursionlimit() // 2):
    old_limit = sys.getrecursionlimit()
    sys.setrecursionlimit(new_limit)
    for name, f, ref in (('chain', ch.chain, ch.chain_called), ('chain_after', ch.chain_after, ch.chain_after_called)):
        for _ in range(3):
            got = first_failing(f, new_limit - 80, new_limit + 10)
            want = first_failing(ref, new_limit - 80, new_limit + 10)
            OUT.append((name, new_limit == old_limit, got is not None, got == want))
        # the call that just fits builds what it builds
        n = want - 1
        c = f(n)
        length = 0
        while c is not None:
            length += 1
            c = c.nxt
        OUT.append((name, length == (n + 1 if name == 'chain_after' else 1)))
    sys.setrecursionlimit(old_limit)


# ---- 3. a field holds another type while the recursion runs
class TNode:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right


def tmake(d, x, k, hook):
    if d > 0:
        d -= 1
        half = 1 << d
        return TNode(d, tmake(d, x, k, hook), tmake(d, x, k - half, hook))
    if k == 0:
        hook()
    if x > 0:
        return TNode(x, None, None)
    return TNode(-x, None, None)


def leaves_of(root):
    out, st = [], [root]
    while st:
        n = st.pop()
        out.append(n)
        if n.left is not None:
            st.append(n.right)
            st.append(n.left)
    return out


def tsum(nodes):
    # a loop that reads the field (as typed, while it has held one type)
    t = 0
    for n in nodes:
        t += n.value
    return t


def poison_float():
    TNode(0.25, None, None)


def poison_str():
    TNode('s', None, None)


for _ in range(ROUNDS):
    tsum(leaves_of(tmake(5, 3, -1, nothing)))
OUT.append(tsum(leaves_of(tmake(5, 3, -1, nothing))))
OUT.append(tsum(leaves_of(tmake(5, 2.5, -1, nothing))))     # a float where ints were stored
OUT.append(tsum(leaves_of(tmake(5, 3, 17, poison_float))))   # another site stores a float, half way
OUT.append(tsum(leaves_of(tmake(5, -2, 9, poison_float))))
nodes = leaves_of(tmake(5, 4, 30, poison_str))
OUT.append(tsum(nodes))
nodes[3].value = 'x'
try:
    tsum(nodes)
except TypeError:
    OUT.append('TypeError')
nodes[3].value = 10 ** 30
OUT.append(tsum(nodes))
for _ in range(ROUNDS):
    tsum(leaves_of(tmake(5, 3, -1, nothing)))
OUT.append(tsum(leaves_of(tmake(5, 3, -1, nothing))))
OUT.append(tsum(leaves_of(tmake(5, 1.5, -1, nothing))))


# a field whose node knew one type when the body was compiled, given another on a path the body knows the type of
class UNode:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right


def umake(d, x):
    if d > 0:
        d -= 1
        return UNode(d, umake(d, x), umake(d, x))
    if x > 0:
        return UNode(x + 1, None, None)
    return UNode(x - 1, None, None)


for _ in range(ROUNDS):
    tsum(leaves_of(umake(5, 3)))
OUT.append(tsum(leaves_of(umake(5, 3))))
OUT.append(tsum(leaves_of(umake(5, 2.5))))
OUT.append(tsum(leaves_of(umake(5, -0.5))))
OUT.append(tsum(leaves_of(umake(5, 3))))


# abs() of a value of unknown type: the body has a path for an int and one for a float, and on the second it knows
# the argument is a float while the field's node, compiled after ints only, says int
class VNode:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right


def vmake(d, x):
    if d > 0:
        d -= 1
        return VNode(d, vmake(d, x), vmake(d, x))
    return VNode(abs(x), None, None)


def vsum(nodes):
    # a reader of this class's field of its own: compiled while the node says int, it reads the field as one
    t = 0
    for n in nodes:
        t += n.value
    return t


for _ in range(ROUNDS):
    vsum(leaves_of(vmake(5, -3)))
OUT.append(vsum(leaves_of(vmake(5, -3))))
OUT.append(vsum(leaves_of(vmake(5, -2.5))))
OUT.append(vsum(leaves_of(vmake(5, 4))))
for _ in range(ROUNDS):
    vsum(leaves_of(vmake(5, -3)))
OUT.append(vsum(leaves_of(vmake(5, 1.25))))


# ---- 4. classes that inherit one __init__, constructed in turn (their plan is shared, validated for each in turn)
class Base:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right


class A(Base):
    pass


class B(Base):
    def kind(self):
        return 'b'


class C(Base):
    pass


def amake(d, k):
    if d > 0:
        d -= 1
        if k % 2:
            return A(k, amake(d, k * 2), amake(d, k * 2 + 1))
        return B(k, amake(d, k * 2), amake(d, k * 2 + 1))
    if k % 3 == 0:
        return A(k, None, None)
    return B(-k, None, None)


def cmake(d, k):
    if d > 0:
        d -= 1
        return C(k, cmake(d, k * 2), cmake(d, k * 2 + 1))
    if k % 2:
        return A(k, None, None)
    return C(k, None, None)


for _ in range(ROUNDS):
    amake(7, 1)
    cmake(6, 1)
OUT.append(sig(amake(7, 1)))
OUT.append(sig(cmake(6, 1)))
# one of them made elsewhere in between: the plan is validated for it, then for the others again
for i in range(20):
    C(i, None, None)
    OUT.append((sig(amake(6, i + 1)), sig(cmake(5, i + 1))))
# the base's __init__ replaced, then put back
saved = Base.__init__
Base.__init__ = init_scaled
OUT.append((sig(amake(6, 1)), sig(cmake(5, 1))))
Base.__init__ = saved
for _ in range(ROUNDS):
    amake(7, 1)
    cmake(6, 1)
OUT.append((sig(amake(6, 1)), sig(cmake(5, 1))))

EXPECTED = [('init', 0, (127, 64, 0, [('SNode0', 127)])),
 ('init', 0, (127, 6400, 0, [('SNode0', 127)])),
 ('init', 0, 'changed', (127, 6400, 0, [('SNode0', 127)])),
 ('init', 0, 'changed', (127, 6400, 0, [('SNode0', 127)])),
 ('init', 0, 'changed', (127, 6400, 0, [('SNode0', 127)])),
 ('init', 0, 'restored', (127, 64, 0, [('SNode0', 127)])),
 ('init', 21, (127, 64, 0, [('SNode1', 127)])),
 ('init', 21, (127, 4321, 0, [('SNode1', 127)])),
 ('init', 21, 'changed', (127, 6400, 0, [('SNode1', 127)])),
 ('init', 21, 'changed', (127, 6400, 0, [('SNode1', 127)])),
 ('init', 21, 'changed', (127, 6400, 0, [('SNode1', 127)])),
 ('init', 21, 'restored', (127, 64, 0, [('SNode1', 127)])),
 ('init', 63, (127, 64, 0, [('SNode2', 127)])),
 ('init', 63, (127, 163, 0, [('SNode2', 127)])),
 ('init', 63, 'changed', (127, 6400, 0, [('SNode2', 127)])),
 ('init', 63, 'changed', (127, 6400, 0, [('SNode2', 127)])),
 ('init', 63, 'changed', (127, 6400, 0, [('SNode2', 127)])),
 ('init', 63, 'restored', (127, 64, 0, [('SNode2', 127)])),
 ('init_planned', 0, (127, 64, 0, [('SNode3', 127)])),
 ('init_planned', 0, (127, 889, 0, [('SNode3', 127)])),
 ('init_planned', 0, 'changed', (127, 889, 0, [('SNode3', 127)])),
 ('init_planned', 0, 'changed', (127, 889, 0, [('SNode3', 127)])),
 ('init_planned', 0, 'changed', (127, 889, 0, [('SNode3', 127)])),
 ('init_planned', 0, 'restored', (127, 64, 0, [('SNode3', 127)])),
 ('init_planned', 21, (127, 64, 0, [('SNode4', 127)])),
 ('init_planned', 21, (127, 637, 0, [('SNode4', 127)])),
 ('init_planned', 21, 'changed', (127, 889, 0, [('SNode4', 127)])),
 ('init_planned', 21, 'changed', (127, 889, 0, [('SNode4', 127)])),
 ('init_planned', 21, 'changed', (127, 889, 0, [('SNode4', 127)])),
 ('init_planned', 21, 'restored', (127, 64, 0, [('SNode4', 127)])),
 ('init_planned', 63, (127, 64, 0, [('SNode5', 127)])),
 ('init_planned', 63, (127, 112, 0, [('SNode5', 127)])),
 ('init_planned', 63, 'changed', (127, 889, 0, [('SNode5', 127)])),
 ('init_planned', 63, 'changed', (127, 889, 0, [('SNode5', 127)])),
 ('init_planned', 63, 'changed', (127, 889, 0, [('SNode5', 127)])),
 ('init_planned', 63, 'restored', (127, 64, 0, [('SNode5', 127)])),
 ('property', 0, (127, 64, 0, [('SNode6', 127)])),
 ('property', 0, (127, 64064, 0, [('SNode6', 127)])),
 ('property', 0, 'changed', (127, 64064, 0, [('SNode6', 127)])),
 ('property', 0, 'changed', (127, 64064, 0, [('SNode6', 127)])),
 ('property', 0, 'changed', (127, 64064, 0, [('SNode6', 127)])),
 ('property', 0, 'restored', (127, 64, 0, [('SNode6', 127)])),
 ('property', 21, (127, 64, 0, [('SNode7', 127)])),
 ('property', 21, (127, 43064, 0, [('SNode7', 127)])),
 ('property', 21, 'changed', (127, 64064, 0, [('SNode7', 127)])),
 ('property', 21, 'changed', (127, 64064, 0, [('SNode7', 127)])),
 ('property', 21, 'changed', (127, 64064, 0, [('SNode7', 127)])),
 ('property', 21, 'restored', (127, 64, 0, [('SNode7', 127)])),
 ('property', 63, (127, 64, 0, [('SNode8', 127)])),
 ('property', 63, (127, 1064, 0, [('SNode8', 127)])),
 ('property', 63, 'changed', (127, 64064, 0, [('SNode8', 127)])),
 ('property', 63, 'changed', (127, 64064, 0, [('SNode8', 127)])),
 ('property', 63, 'changed', (127, 64064, 0, [('SNode8', 127)])),
 ('property', 63, 'restored', (127, 64, 0, [('SNode8', 127)])),
 ('new', 0, (127, 64, 0, [('SNode9', 127)])),
 ('new', 0, (127, 64, 127, [('SNode9', 127)])),
 ('new', 0, 'changed', (127, 64, 127, [('SNode9', 127)])),
 ('new', 0, 'changed', (127, 64, 127, [('SNode9', 127)])),
 ('new', 0, 'changed', (127, 64, 127, [('SNode9', 127)])),
 ('new', 0, 'restored', (127, 64, 127, [('SNode9', 127)])),
 ('new', 21, (127, 64, 0, [('SNode10', 127)])),
 ('new', 21, (127, 64, 88, [('SNode10', 127)])),
 ('new', 21, 'changed', (127, 64, 127, [('SNode10', 127)])),
 ('new', 21, 'changed', (127, 64, 127, [('SNode10', 127)])),
 ('new', 21, 'changed', (127, 64, 127, [('SNode10', 127)])),
 ('new', 21, 'restored', (127, 64, 127, [('SNode10', 127)])),
 ('new', 63, (127, 64, 0, [('SNode11', 127)])),
 ('new', 63, (127, 64, 7, [('SNode11', 127)])),
 ('new', 63, 'changed', (127, 64, 127, [('SNode11', 127)])),
 ('new', 63, 'changed', (127, 64, 127, [('SNode11', 127)])),
 ('new', 63, 'changed', (127, 64, 127, [('SNode11', 127)])),
 ('new', 63, 'restored', (127, 64, 127, [('SNode11', 127)])),
 ('chain', True, True, True),
 ('chain', True, True, True),
 ('chain', True, True, True),
 ('chain', True),
 ('chain_after', True, True, True),
 ('chain_after', True, True, True),
 ('chain_after', True, True, True),
 ('chain_after', True),
 ('chain', False, True, True),
 ('chain', False, True, True),
 ('chain', False, True, True),
 ('chain', True),
 ('chain_after', False, True, True),
 ('chain_after', False, True, True),
 ('chain_after', False, True, True),
 ('chain_after', True),
 122,
 106.0,
 122,
 90,
 154,
 'TypeError',
 1000000000000000000000000000153,
 122,
 74.0,
 154,
 138.0,
 -22.0,
 154,
 122,
 106.0,
 154,
 66.0,
 (255, 128, 0, [('A', 107), ('B', 148)]),
 (127, 8128, 0, [('A', 32), ('C', 95)]),
 ((127, -64, 0, [('A', 53), ('B', 74)]), (63, 2016, 0, [('A', 16), ('C', 47)])),
 ((127, -149, 0, [('A', 52), ('B', 75)]), (63, 3381, 0, [('A', 16), ('C', 47)])),
 ((127, 276, 0, [('A', 54), ('B', 73)]), (63, 4746, 0, [('A', 16), ('C', 47)])),
 ((127, -193, 0, [('A', 52), ('B', 75)]), (63, 6111, 0, [('A', 16), ('C', 47)])),
 ((127, -278, 0, [('A', 53), ('B', 74)]), (63, 7476, 0, [('A', 16), ('C', 47)])),
 ((127, 531, 0, [('A', 53), ('B', 74)]), (63, 8841, 0, [('A', 16), ('C', 47)])),
 ((127, -322, 0, [('A', 53), ('B', 74)]), (63, 10206, 0, [('A', 16), ('C', 47)])),
 ((127, -407, 0, [('A', 52), ('B', 75)]), (63, 11571, 0, [('A', 16), ('C', 47)])),
 ((127, 786, 0, [('A', 54), ('B', 73)]), (63, 12936, 0, [('A', 16), ('C', 47)])),
 ((127, -451, 0, [('A', 52), ('B', 75)]), (63, 14301, 0, [('A', 16), ('C', 47)])),
 ((127, -536, 0, [('A', 53), ('B', 74)]), (63, 15666, 0, [('A', 16), ('C', 47)])),
 ((127, 1041, 0, [('A', 53), ('B', 74)]), (63, 17031, 0, [('A', 16), ('C', 47)])),
 ((127, -580, 0, [('A', 53), ('B', 74)]), (63, 18396, 0, [('A', 16), ('C', 47)])),
 ((127, -665, 0, [('A', 52), ('B', 75)]), (63, 19761, 0, [('A', 16), ('C', 47)])),
 ((127, 1296, 0, [('A', 54), ('B', 73)]), (63, 21126, 0, [('A', 16), ('C', 47)])),
 ((127, -709, 0, [('A', 52), ('B', 75)]), (63, 22491, 0, [('A', 16), ('C', 47)])),
 ((127, -794, 0, [('A', 53), ('B', 74)]), (63, 23856, 0, [('A', 16), ('C', 47)])),
 ((127, 1551, 0, [('A', 53), ('B', 74)]), (63, 25221, 0, [('A', 16), ('C', 47)])),
 ((127, -838, 0, [('A', 53), ('B', 74)]), (63, 26586, 0, [('A', 16), ('C', 47)])),
 ((127, -923, 0, [('A', 52), ('B', 75)]), (63, 27951, 0, [('A', 16), ('C', 47)])),
 ((127, -6400, 0, [('A', 53), ('B', 74)]), (63, 201600, 0, [('A', 16), ('C', 47)])),
 ((127, -64, 0, [('A', 53), ('B', 74)]), (63, 2016, 0, [('A', 16), ('C', 47)]))]

for i in range(len(EXPECTED)):
    assert OUT[i] == EXPECTED[i], (i, OUT[i], EXPECTED[i])
assert len(OUT) == len(EXPECTED), (len(OUT), len(EXPECTED))

# ---- 5. tracing switched on half way (here only: TinyPy's line profiler sets the trace function, and it stays set
# to the end of the program). Every construction made from then on runs __init__, where the profiler counts it.
try:
    import tinypy
except ImportError:
    tinypy = None


class TrNode:
    def __init__(self, value, left, right):
        self.value = value  # TRACED_LINE
        self.left = left
        self.right = right


def start_tracing():
    tinypy.profiler_begin()


def trmake(d, k):
    if d > 0:
        d -= 1
        half = 1 << d
        return TrNode(None, trmake(d, k), trmake(d, k - half))
    if k == 0:
        start_tracing()
    return TrNode(1, None, None)


if tinypy is not None and hasattr(tinypy, 'profiler_begin'):
    for _ in range(ROUNDS):
        trmake(6, -1)
    K, D = 37, 6
    root = trmake(D, K)
    report = tinypy.profiler_report()
    traced_line = [i + 1 for i, line in enumerate(open(__file__).read().split('\n')) if 'TRACED_LINE' in line and 'self.' in line][0]
    hits = 0
    for name, rows in report['records'].items():
        if name.endswith('fast_constructs.py'):
            for row in rows:
                if row[0] == traced_line:
                    hits += row[1]
    total = (1 << (D + 1)) - 1
    before = 2 * K - bin(K).count('1')   # made in postorder before the leaf numbered K
    assert hits == total - before, (hits, total - before)
    assert sig(root) == (total, 1 << D, 0, [('TrNode', total)])

print('fast constructs ok')
