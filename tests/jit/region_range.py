"""Range loops heading native regions, iterated in registers.

The counter lives in a register and is written back into the iterator only
when the region is left; the loop variable is a register value too. Every exit
must leave the iterator and the loop variable as the interpreter would.
"""

BIG = 9223372036854775807
SMALL = -BIG - 1


def last_value(n):
    i = -1
    for i in range(n):
        pass
    return i


def walk(start, stop, step):
    total = 0
    count = 0
    last = None
    for i in range(start, stop, step):
        total += i
        count += 1
        last = i
    return total, count, last


def with_break(n, k):
    for i in range(n):
        if i == k:
            break
    return i


def resume_iterator(n, k):
    it = iter(range(n))
    for x in it:
        if x == k:
            break
    return list(it)


# Warm every loop well past the JIT thresholds, then check the edge cases.
for _ in range(30):
    assert last_value(2000) == 1999
    assert walk(0, 2000, 1) == (1999000, 2000, 1999)
    assert with_break(2000, 1500) == 1500
    assert resume_iterator(2000, 1990) == list(range(1991, 2000))

assert last_value(0) == -1
assert last_value(1) == 0
assert walk(5, 5, 1) == (0, 0, None)
assert walk(10, 0, -3) == (22, 4, 1)
assert walk(-7, 30, 9) == (-7 + 2 + 11 + 20 + 29, 5, 29)
assert walk(0, 10, 100) == (0, 1, 0)
assert with_break(10, 20) == 9
assert resume_iterator(10, 3) == [4, 5, 6, 7, 8, 9]
assert resume_iterator(10, 9) == []

# Near the ends of the int range the step overflows: iteration stops instead
# of wrapping around.
assert walk(BIG - 20, BIG, 7) == (3 * BIG - 20 - 13 - 6, 3, BIG - 6)
assert walk(SMALL + 20, SMALL, -7) == (3 * SMALL + 20 + 13 + 6, 3, SMALL + 6)
assert walk(BIG - 1, BIG, BIG) == (BIG - 1, 1, BIG - 1)
assert walk(SMALL, BIG, BIG) == (SMALL + SMALL + BIG + SMALL + 2 * BIG, 3, SMALL + 2 * BIG)


# A value changing type mid-loop leaves through a guard, and the interpreter
# carries on from the right iteration.
def drift(n):
    t = 0
    for i in range(n):
        if i == n - 5:
            t = t + 0.5
        t += i
    return t


for _ in range(30):
    assert drift(2000) == 1999000.5
assert drift(10) == 45.5


# Results of inlined calls travel through typed header phis.
def add(a, b):
    return a + b


class Counter:
    def bump(self, value):
        return value + 1


def calls(n, counter, extra):
    total = 0
    for i in range(n):
        total = add(total, i)
        total = counter.bump(total)
        if i == n - 2:
            total = add(total, extra)
    return total


counter = Counter()
for _ in range(30):
    assert calls(2000, counter, 0) == 1999000 + 2000
assert calls(100, counter, 0.25) == 4950 + 100 + 0.25
assert calls(100, counter, 0) == 4950 + 100


# A call the region cannot inline is a hole: control comes back through a side
# entry, which reloads the counter from the iterator.
def holes(n):
    seen = []
    total = 0
    for i in range(n):
        total += i
        seen.append(i)
    return total, len(seen), seen[0], seen[-1]


for _ in range(30):
    assert holes(2000) == (1999000, 2000, 0, 1999)
assert holes(1) == (0, 1, 0, 0)


def nested(n, m):
    total = 0
    for i in range(n):
        for j in range(m):
            total += i * j
    return total, i, j


for _ in range(10):
    assert nested(60, 70) == (sum(range(60)) * sum(range(70)), 59, 69)
assert nested(3, 1) == (0, 2, 0)


def downward(n):
    seen = 0
    total = 0
    for i in range(n, -n, -1):
        total += i
        seen += 1
    return total, seen, i


for _ in range(30):
    assert downward(1000) == (1000, 2000, -999)


# A module-level loop: the loop variable is a global.
acc = 0
for g in range(3000):
    acc += g
assert acc == sum(range(3000)) and g == 2999

for g in range(0):
    acc = -1
assert acc == sum(range(3000)) and g == 2999
