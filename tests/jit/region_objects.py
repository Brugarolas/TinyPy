# Instances in native loop regions: field reads, inlined dunders and
# constructions. Every guard failure redoes the operation in the interpreter.
import gc


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def get(self):
        return self.x + 1

    def __lt__(self, other):
        return self.x < other.x

    def __add__(self, other):
        return P(self.x + other.x, self.y + other.y)

    def __sub__(self, other):
        return self.x - other.x

    def __truediv__(self, other):
        return self.x / other.x


def fields(p, n):
    t = 0
    for i in range(n):
        t += p.x + p.y
    return t


p = P(3, 4)
for _ in range(20):
    assert fields(p, 1000) == 7000
assert fields(P(1.5, 2), 1000) == 3500.0          # another field type
assert fields(P(3, 4.5), 1000) == 7500.0


# Fields changed, added and deleted while the loop runs.
def touch(p, i):
    if i == 300:
        p.x = 10
    if i == 600:
        p.z = 1                                   # another shape
    if i == 800:
        p.y = 0.5


def fields_touched(p, n):
    t = 0
    for i in range(n):
        t += p.x + p.y
        touch(p, i)
    return t


assert fields_touched(P(3, 4), 1000) == 301 * 7 + 500 * 14 + 199 * 10.5


def remove(p, i):
    if i == 500:
        del p.y


def fields_removed(p, n):
    t = 0
    for i in range(n):
        t += p.x + p.y
        remove(p, i)
    return t


try:
    fields_removed(P(3, 4), 1000)
    assert False
except AttributeError:
    pass


# A class attribute that takes precedence over the instance field.
class Q(P):
    pass


def fields_q(q, n):
    t = 0
    for i in range(n):
        t += q.x + q.y
        if i == 500:
            Q.x = property(lambda self: 100)
    return t


assert fields_q(Q(3, 4), 1000) == 501 * 7 + 499 * 104


# Methods reading fields.
def getters(p, n):
    t = 0
    for i in range(n):
        t += p.get()
    return t


for _ in range(20):
    assert getters(P(3, 4), 1000) == 4000
assert getters(P(2.5, 0), 1000) == 3500.0


# Comparison dunders in branches and as values.
def compares(a, b, n):
    c = 0
    for i in range(n):
        if a < b:
            c += 1
    return c


def differences(a, b, n):
    t = 0
    for i in range(n):
        t += a - b
    return t


for _ in range(20):
    assert compares(P(1, 0), P(2, 0), 1000) == 1000
    assert compares(P(3, 0), P(2, 0), 1000) == 0
    assert differences(P(5, 0), P(2, 0), 1000) == 3000
assert compares(P(1.5, 0), P(2, 0), 1000) == 1000


class R(P):
    def __lt__(self, other):
        return False


assert compares(R(1, 0), P(2, 0), 1000) == 0        # another left type


def patched_lt(self, other):
    return True


def compares_patched(a, b, n):
    c = 0
    for i in range(n):
        if a < b:
            c += 1
        if i == 500:
            P.__lt__ = patched_lt
    return c


assert compares_patched(P(3, 0), P(2, 0), 1000) == 499


def restore_lt(self, other):
    return self.x < other.x


P.__lt__ = restore_lt


# Division by zero inside an inlined dunder.
def ratios(a, b, n):
    t = 0.0
    for i in range(n):
        t += a / b
    return t


for _ in range(20):
    assert ratios(P(3, 0), P(2, 0), 100) == 150.0
try:
    ratios(P(3, 0), P(0, 0), 100)
    assert False
except ZeroDivisionError:
    pass


# Dunders constructing their result; constructions escaping into globals.
def adds(a, b, n):
    t = 0
    for i in range(n):
        s = a + b
        t += s.y
    return t


for _ in range(20):
    assert adds(P(1, 2), P(3, 4), 1000) == 6000

last = None
for i in range(20000):
    last = P(i, i + 1)
assert (last.x, last.y) == (19999, 20000)

acc = P(0, 0)
one = P(1, 2)
for i in range(20000):
    acc = acc + one
assert (acc.x, acc.y) == (20000, 40000)


# __init__ redefined while a loop constructs.
def init2(self, x, y):
    self.x = y
    self.y = x


def redefine(i):
    if i == 10000:
        P.__init__ = init2


last = None
for i in range(20000):
    last = P(i, -i)
    redefine(i)
assert (last.x, last.y) == (-19999, 19999)


def init1(self, x, y):
    self.x = x
    self.y = y


P.__init__ = init1

# Many constructions and collections: every instance stays valid.
keep = []
for i in range(30000):
    v = P(i, i * 2)
    if i % 1000 == 0:
        keep.append(v)
        gc.collect()
assert [k.y - 2 * k.x for k in keep] == [0] * 30
assert [k.x for k in keep] == list(range(0, 30000, 1000))

print("region_objects ok")
