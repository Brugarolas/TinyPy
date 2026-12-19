# Calls inlined into a loop region whose callee has real control flow:
# `and`/`or` chains whose jumps share targets, values that meet after an
# `if`, several returns, list fields read and stored through subscripts, and
# sides of a branch that had never run when the region was compiled.


class Grid:
    def __init__(self, n):
        self.limit = n
        self.flags = [False] * (n + 1)
        self.counts = [0] * (n + 1)

    # `and` + `or` sharing their targets (Atkin's first step).
    def step1(self, x, y):
        n = (4 * x * x) + (y * y)
        if n <= self.limit and (n % 12 == 1 or n % 12 == 5):
            self.flags[n] = not self.flags[n]

    # A side that never runs while x == 1 (x > y is false for every y).
    def step3(self, x, y):
        n = (3 * x * x) - (y * y)
        if x > y and n <= self.limit and n % 12 == 11:
            self.flags[n] = not self.flags[n]

    # A parameter reassigned in one arm only: the join must see both values.
    def bump(self, x, y):
        if y % 3 == 0:
            x = x + 100
        self.counts[y] = x

    # Several returns of numbers.
    def pick(self, y):
        if y % 4 == 0:
            return y * 2
        elif y % 4 == 1 or y % 4 == 2:
            return y + 7
        return 0 - y

    def run(self, x):
        y = 1
        total = 0
        while y * y < self.limit:
            self.step1(x, y)
            self.step3(x, y)
            self.bump(x, y)
            total += self.pick(y)
            y += 1
        return total


def reference(n, xs):
    flags = [False] * (n + 1)
    counts = [0] * (n + 1)
    totals = []
    for x in xs:
        y = 1
        total = 0
        while y * y < n:
            m = 4 * x * x + y * y
            if m <= n and (m % 12 == 1 or m % 12 == 5):
                flags[m] = not flags[m]
            m = 3 * x * x - y * y
            if x > y and m <= n and m % 12 == 11:
                flags[m] = not flags[m]
            counts[y] = x + 100 if y % 3 == 0 else x
            if y % 4 == 0:
                total += y * 2
            elif y % 4 == 1 or y % 4 == 2:
                total += y + 7
            else:
                total += 0 - y
            y += 1
        totals.append(total)
    return flags, counts, totals


N = 40000
XS = [1, 1, 1, 2, 3, 5, 8, 13, 50, 120]
g = Grid(N)
totals = []
for x in XS:
    totals.append(g.run(x))
flags, counts, expected = reference(N, XS)
assert totals == expected, (totals, expected)
assert g.counts == counts
assert g.flags == flags
assert len([f for f in g.flags if f]) == len([f for f in flags if f]) > 0


# The list a field holds is replaced, and its items change type: the region
# must notice (guards) rather than store into the old one.
class Box:
    def __init__(self):
        self.items = [0] * 64

    def put(self, i, v):
        if i % 2 == 0 and v > 0:
            self.items[i] = v

    def fill(self, v):
        i = 0
        while i < 64:
            self.put(i, v)
            i += 1


b = Box()
for v in range(1, 40):
    b.fill(v)
assert b.items == [39 if i % 2 == 0 else 0 for i in range(64)]
old = b.items
b.items = [0.5] * 64
b.fill(3)
assert old == [39 if i % 2 == 0 else 0 for i in range(64)]
assert b.items == [3 if i % 2 == 0 else 0.5 for i in range(64)]
b.items = [True] * 64
b.fill(-1)
assert b.items == [True] * 64
b.fill(2)
assert b.items == [2 if i % 2 == 0 else True for i in range(64)]


# A guard that fails right after an inlined call that wrote: the exit must
# resume after the call, not run it (and toggle the flag) again.
class Toggle:
    def __init__(self):
        self.bits = [False] * 100

    def flip(self, i):
        if i >= 0 and i < 100:
            self.bits[i] = not self.bits[i]

    def go(self, vals):
        i = 0
        s = 0
        while i < 100:
            self.flip(i)
            s = s + vals[i]
            i += 1
        return s


t = Toggle()
ints = list(range(100))
for k in range(30):
    assert t.go(ints) == 4950
    assert t.bits == [k % 2 == 0] * 100
mixed = list(range(100))
mixed[57] = 0.5
mixed[90] = 'x'
try:
    t.go(mixed)
    assert False
except TypeError:
    pass
# 30 runs flipped every bit an even number of times; the last one flipped
# bits 0..90 once more (the TypeError came after flipping bit 90).
assert t.bits == [True] * 91 + [False] * 9, t.bits
mixed[90] = 90
assert t.go(mixed) == 4950 - 57 + 0.5
assert t.bits == [False] * 91 + [True] * 9
