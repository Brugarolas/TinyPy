# Inlined callees with attribute writes, nested calls and while loops. Heap
# writes are performed when the inlined body returns; any failed speculation
# runs the original call, which must then see no partial effect.


class Counter:
    def __init__(self):
        self.count = 0
        self.total = 0
        self.limit = 10

    def bump(self, k):
        # Two writes, then a check that can fail (overflow) after them.
        self.count = self.count + 1
        self.total = self.total + k
        return self.total * k

    def reset(self):
        self.count = 0
        self.total = 0


def bump_many(c, n, k):
    r = 0
    i = 0
    while i < n:
        r = c.bump(k)
        i += 1
    return r


c = Counter()
assert bump_many(c, 500, 3) == 1500 * 3
assert (c.count, c.total) == (500, 1500)
# Overflow in the multiplication after both pending writes: the original call
# runs instead and performs each write exactly once.
big = 2 ** 40
c.reset()
expected = Counter()
for _ in range(3):
    expected.bump(big)
assert bump_many(c, 3, big) == expected.total * big
assert (c.count, c.total) == (3, 3 * big)


# A write and a read of the same attribute through two names of one object.
class Cell:
    def __init__(self, v):
        self.v = v

    def put_and_read(self, other):
        self.v = other.v + 1
        return other.v


def alias_loop(a, b, n):
    r = 0
    for _ in range(n):
        r = a.put_and_read(b)
    return r


x, y = Cell(1), Cell(10)
assert alias_loop(x, y, 100) == 10 and x.v == 11
z = Cell(5)
assert alias_loop(z, z, 3) == 8 and z.v == 8   # aliased: the original call


# List writes followed by reads of the same and of other items.
class Buffer:
    def __init__(self, n):
        self.items = [0] * n

    def put_get(self, i, v):
        self.items[i] = v
        return self.items[i] + 1

    def put_other(self, i, j, v):
        self.items[i] = v
        return self.items[j]


def fill(buf, n):
    s = 0
    for i in range(n):
        s += buf.put_get(i % 8, i)
        s += buf.put_other(i % 8, (i + 1) % 8, -i)
    return s


b = Buffer(8)
ref = [0] * 8
s_ref = 0
for i in range(300):
    ref[i % 8] = i
    s_ref += ref[i % 8] + 1
    ref[i % 8] = -i
    s_ref += ref[(i + 1) % 8]
assert fill(b, 300) == s_ref and b.items == ref


# Nested calls: methods of self and functions of this module.
def clamp(v, lo, hi):
    if v < lo:
        return lo
    if v > hi:
        return hi
    return v


class Shape:
    def __init__(self, w, h):
        self.w = w
        self.h = h

    def width(self):
        return self.w

    def height(self):
        return self.h

    def area(self):
        return self.width() * self.height()

    def clipped(self, v):
        return clamp(v, 0, self.area()) + 1


def areas(shapes, n):
    total = 0
    for _ in range(n):
        for s in shapes:
            total += s.area() + s.clipped(total % 50)
    return total


def areas_reference(shapes, n):
    total = 0
    for _ in range(n):
        for s in shapes:
            a = s.w * s.h
            v = total % 50
            total += a + min(max(v, 0), a) + 1
    return total


shapes = [Shape(2, 3), Shape(4, 5), Shape(1, 1)]
assert areas(shapes, 100) == areas_reference(shapes, 100)


# Replacing a nested method or rebinding the nested global after compilation.
def new_height(self):
    return 100


Shape.height = new_height
assert areas(shapes, 3) == areas_reference([Shape(2, 100), Shape(4, 100), Shape(1, 100)], 3)


def other_clamp(v, lo, hi):
    return -1


saved_clamp = clamp
clamp = other_clamp
total = 0
for s in shapes:
    total += s.clipped(7)
assert total == 0
clamp = saved_clamp


# Recursion is never inlined into itself.
class Node:
    def __init__(self, v, nxt):
        self.v = v
        self.nxt = nxt

    def depth(self):
        if self.nxt is None:
            return 1
        return 1 + self.nxt.depth()


chain = None
for i in range(20):
    chain = Node(i, chain)


def depths(n):
    s = 0
    for _ in range(n):
        s += chain.depth()
    return s


assert depths(50) == 50 * 20


# While loops inside the inlined callee.
class Summer:
    def __init__(self, step):
        self.step = step

    def sum_to(self, n):
        s = 0
        i = 0
        while i < n:
            s += i * self.step
            i += 1
        return s

    def first_over(self, limit):
        v = 0.5
        while True:
            v = v * 1.5
            if v > limit:
                break
        return v

    def changes_type(self, n):
        acc = 0
        i = 0
        while i < n:
            acc = acc + 0.5      # int at entry, float after one iteration
            i += 1
        return acc


def run_summer(sm, n):
    r = 0
    for k in range(n):
        r += sm.sum_to(k % 20)
    return r


sm = Summer(3)
assert run_summer(sm, 400) == sum([3 * (k % 20) * (k % 20 - 1) // 2 for k in range(400)])


def run_first_over(sm, n):
    r = 0.0
    for k in range(n):
        r += sm.first_over(k)
    return r


def first_over_reference(limit):
    v = 0.5
    while True:
        v = v * 1.5
        if v > limit:
            return v


assert run_first_over(sm, 200) == sum([first_over_reference(k) for k in range(200)])


def run_changes_type(sm, n):
    r = 0
    for k in range(n):
        r += sm.changes_type(3)
    return r


assert run_changes_type(sm, 100) == 150.0


# A loop longer than the inlined iteration budget falls back to the call.
def run_long(sm, n):
    r = 0
    for _ in range(n):
        r = sm.sum_to(100000)
    return r


assert run_long(sm, 20) == 3 * 100000 * 99999 // 2
