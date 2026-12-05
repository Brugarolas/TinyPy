# Inlined methods with field reads, floats, larger bodies and a final list
# store. Every speculation failure must run the original call exactly once.
import gc


class Sieve:
    def __init__(self, limit):
        self.limit = limit
        self.prime = [False] * (limit + 1)

    def step1(self, x, y):
        n = (4 * x * x) + (y * y)
        if n <= self.limit and (n % 12 == 1 or n % 12 == 5):
            self.prime[n] = not self.prime[n]

    def step3(self, x, y):
        n = (3 * x * x) - (y * y)
        if x > y and n <= self.limit and n % 12 == 11:
            self.prime[n] = not self.prime[n]

    def run(self, xs, ys):
        x = 1
        while x < xs:
            y = 1
            while y < ys:
                self.step1(x, y)
                self.step3(x, y)
                y += 1
            x += 1


def reference(limit, xs, ys):
    prime = [False] * (limit + 1)
    for x in range(1, xs):
        for y in range(1, ys):
            n = 4 * x * x + y * y
            if n <= limit and (n % 12 == 1 or n % 12 == 5):
                prime[n] = not prime[n]
            n = 3 * x * x - y * y
            if x > y and n <= limit and n % 12 == 11:
                prime[n] = not prime[n]
    return prime


s = Sieve(3000)
s.run(40, 40)
assert s.prime == reference(3000, 40, 40)


class Vec:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def dot(self, ox, oy):
        return self.x * ox + self.y * oy

    def scaled_norm(self, d):
        return (self.x * self.x + self.y * self.y) / d


def sum_dots(v, n):
    total = 0.0
    i = 0
    while i < n:
        total = total + v.dot(1.5, i)
        i += 1
    return total


def sum_norms(v, n, d):
    total = 0.0
    i = 0
    while i < n:
        total = total + v.scaled_norm(d)
        i += 1
    return total


v = Vec(2.0, 0.5)
def float_sum(values):
    total = 0.0
    for value in values:
        total = total + value
    return total


assert sum_dots(v, 200) == float_sum([2.0 * 1.5 + 0.5 * i for i in range(200)])
assert sum_norms(v, 100, 4.0) == float_sum([(4.0 + 0.25) / 4.0] * 100)
# Int fields reach the same compiled caller: the float guards fail, the call runs.
assert sum_dots(Vec(3, 4), 50) == float_sum([3 * 1.5 + 4 * i for i in range(50)])
try:
    sum_norms(v, 10, 0.0)
    assert False
except ZeroDivisionError:
    pass
try:
    sum_norms(v, 10, -0.0)
    assert False
except ZeroDivisionError:
    pass


class Counter:
    def __init__(self, n):
        self.counts = [0] * n
        self.limit = n

    def bump(self, i):
        # Read, overflow-checked add, then the only store: never repeated.
        self.counts[i] = self.counts[i] + 1

    def flag(self, i):
        return not self.counts[i]


def bump_all(c, rounds):
    r = 0
    while r < rounds:
        i = 0
        while i < c.limit:
            c.bump(i)
            i += 1
        r += 1


c = Counter(16)
bump_all(c, 300)
assert c.counts == [300] * 16


# Truthiness of list items: ints, bools and None inline; other types fall back.
def count_flags(c, n):
    k = 0
    i = 0
    while i < n:
        if c.flag(i % c.limit):
            k += 1
        i += 1
    return k


c.counts = [0, 1, True, False, None, 2, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0]
assert count_flags(c, 160) == 10 * 9
c.counts[1] = ''   # falsy string: now flagged
c.counts[2] = 'x'  # truthy string: still not flagged
assert count_flags(c, 16) == 10


# Out-of-range and negative indices take the original call (IndexError and
# Python's negative indexing respectively).
def bump_at(c, indices):
    for i in indices:
        c.bump(i)


c = Counter(4)
bump_at(c, [0, 1, 2, 3] * 50)
bump_at(c, [-1, -4])
assert c.counts == [51, 50, 50, 51]
try:
    bump_at(c, [0, 1, 4])
    assert False
except IndexError:
    pass
assert c.counts == [52, 51, 50, 51]

# A container that is not a list: the store falls back and raises (TinyPy
# reports a missing __setitem__ as AttributeError, CPython as TypeError).
c.counts = (1, 2, 3, 4)
try:
    bump_at(c, [0])
    assert False
except (TypeError, AttributeError):
    pass
assert c.counts == (1, 2, 3, 4)


# Shape changes, field type changes and deleted fields after compilation.
class Box:
    def __init__(self, a, b):
        self.a = a
        self.b = b

    def total(self, k):
        if self.a > k:
            return self.a - k
        return self.b + k


def totals(boxes, rounds):
    s = 0
    r = 0
    while r < rounds:
        for b in boxes:
            s = s + b.total(r % 3)
        r += 1
    return s


def totals_reference(boxes, rounds):
    s = 0
    for r in range(rounds):
        for b in boxes:
            k = r % 3
            s += b.a - k if b.a > k else b.b + k
    return s


boxes = [Box(i, 10 * i) for i in range(6)]
assert totals(boxes, 100) == totals_reference(boxes, 100)
boxes[2].extra = 1          # different shape for one instance
boxes[3].a = 2.5            # float field where ints were seen
assert totals(boxes, 30) == totals_reference(boxes, 30)
del boxes[0].b              # deleted field (a == 0 reads b): AttributeError
try:
    totals(boxes, 3)
    assert False
except AttributeError:
    pass
boxes[0].b = 0


# A property added later shadows the instance slot (type_version changes).
def get_a(self):
    return 1000


Box.a = property(get_a)
assert totals(boxes, 3) == len(boxes) * sum([1000 - r % 3 for r in range(3)])
del Box.a
assert totals(boxes[:2], 3) == totals_reference(boxes[:2], 3)


# Replacing the method after compilation: the identity guard fails.
def new_total(self, k):
    return -1


Box.total = new_total
assert totals(boxes, 4) == -4 * len(boxes)


# Overflow follows the original call (the interpreter's semantics).
class Big:
    def __init__(self, v):
        self.v = v

    def grow(self, k):
        return self.v * k + k


big = Big(2 ** 62)
expected = big.grow(3)      # executed once, cold


def grow_loop(b, n):
    r = None
    i = 0
    while i < n:
        r = b.grow(3)
        i += 1
    return r


assert grow_loop(Big(5), 100) == 18
assert grow_loop(big, 100) == expected


# The GC safepoint of the original call is preserved inside hot loops.
class Holder:
    def __init__(self):
        self.items = [0] * 8
        self.limit = 8

    def put(self, i, v):
        self.items[i] = v


def churn(h, n):
    i = 0
    while i < n:
        h.put(i % h.limit, [i])
        if i % 97 == 0:
            gc.collect()
        i += 1


h = Holder()
churn(h, 2000)
gc.collect()
assert [x[0] for x in h.items] == [1992, 1993, 1994, 1995, 1996, 1997, 1998, 1999]
