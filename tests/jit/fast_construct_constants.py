"""Constructions whose arguments are constants (`Node(1, None, None)`), in a
function that calls itself: a fast body writes those into the object as
immediates and gives them no slot of the window. When a check of the
construction fails after the body has done something (here, every leaf calls
step() first), the interpreter makes the call, and reads the arguments from
those slots. Each case makes such a check fail half way: __init__ replaced,
the class's instances sized again, a field whose node knows another type.
Each __init__ is made hot first: a body compiled before its class's
__init__ has code makes that construction an ordinary call.
"""


def leaves(node):
    out, stack = [], [node]
    while stack:
        x = stack.pop()
        if x.left is None:
            out.append((x.value, x.flag, x.ratio, x.tag))
        else:
            stack.append(x.right)
            stack.append(x.left)
    return out


def size(node):
    n, stack = 0, [node]
    while stack:
        x = stack.pop()
        n += 1
        if x.left is not None:
            stack.append(x.left)
            stack.append(x.right)
    return n


# Every kind of scalar constant, and a str (not a scalar: it keeps its slot).
class A:
    def __init__(self, value, flag, ratio, tag, left, right):
        self.value = value
        self.flag = flag
        self.ratio = ratio
        self.tag = tag
        self.left = left
        self.right = right


def scaled(self, value, flag, ratio, tag, left, right):
    self.value = None if value is None else value * 10
    self.flag = flag
    self.ratio = ratio
    self.tag = tag + '!'
    self.left = left
    self.right = right


def step_a(k, at):
    if k == at:
        A.__init__ = scaled


def make_a(d, k, at):
    if d > 0:
        d -= 1
        return A(None, False, 0.0, 'inner', make_a(d, 2 * k, at), make_a(d, 2 * k + 1, at))
    step_a(k, at)
    return A(7, True, -0.0, 'leaf', None, None)


for i in range(300):
    A(1, True, 0.5, 'warm', None, None)
for i in range(30):
    assert leaves(make_a(4, 0, -1)) == [(7, True, -0.0, 'leaf')] * 16
# __init__ replaced at leaf 10 of 32: the leaves before it as they were, it
# and every later one by the new __init__.
got = leaves(make_a(5, 0, 10))
assert got[:10] == [(7, True, -0.0, 'leaf')] * 10, got[:10]
assert got[10:] == [(70, True, -0.0, 'leaf!')] * 22, got[10:]
assert all(str(r[2]) == '-0.0' for r in got)


# The class's instances sized again half way (an instance elsewhere gets more
# attributes than any had): the construction's sizing check fails.
class B:
    def __init__(self, value, flag, ratio, tag, left, right):
        self.value = value
        self.flag = flag
        self.ratio = ratio
        self.tag = tag
        self.left = left
        self.right = right


wide = []


def step_b(k, at):
    if k == at:
        w = B(0, 0, 0, 0, None, None)
        for j in range(12):
            setattr(w, 'extra%d' % j, j)
        wide.append(w)


def make_b(d, k, at):
    if d > 0:
        d -= 1
        return B(None, False, 1.5, 'inner', make_b(d, 2 * k, at), make_b(d, 2 * k + 1, at))
    step_b(k, at)
    return B(-3, None, 2.25, 'leaf', None, None)


for i in range(300):
    B(1, True, 0.5, 'warm', None, None)
for i in range(30):
    assert leaves(make_b(4, 0, -1)) == [(-3, None, 2.25, 'leaf')] * 16
t = make_b(6, 0, 9)
assert leaves(t) == [(-3, None, 2.25, 'leaf')] * 64
assert size(t) == 127 and wide[0].extra11 == 11
for i in range(30):
    assert leaves(make_b(4, 0, -1)) == [(-3, None, 2.25, 'leaf')] * 16


# `value` knew floats only when make_c was compiled; its leaves store the int
# constant 1, so the construction reads the field's node, which says float
# until a store of the int makes it give up.
class C:
    def __init__(self, value, flag, ratio, tag, left, right):
        self.value = value
        self.flag = flag
        self.ratio = ratio
        self.tag = tag
        self.left = left
        self.right = right


calls_c = [0]


def step_c(k, at):
    calls_c[0] += 1


def make_c(d, k, at):
    if d > 0:
        d -= 1
        return C(0.5, True, 0.5, 'inner', make_c(d, 2 * k, at), make_c(d, 2 * k + 1, at))
    step_c(k, at)
    if at < 0:
        return C(2.0, False, 0.25, 'leaf', None, None)
    return C(1, False, 0.25, 'leaf', None, None)


def total(node):
    s, stack = 0, [node]
    while stack:
        x = stack.pop()
        s += x.value
        if x.left is not None:
            stack.append(x.left)
            stack.append(x.right)
    return s


for i in range(300):
    C(1.0, True, 0.5, 'warm', None, None)
for i in range(30):
    assert total(make_c(4, 0, -1)) == 15 * 0.5 + 16 * 2.0
t = make_c(5, 0, 0)
got = leaves(t)
assert got == [(1, False, 0.25, 'leaf')] * 32 and all(type(r[0]) is int for r in got)
assert total(t) == 31 * 0.5 + 32
for i in range(30):
    assert total(make_c(4, 0, 0)) == 15 * 0.5 + 16

print('ok')
