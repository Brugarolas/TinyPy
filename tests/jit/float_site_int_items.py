# A float site of a loop region (the profile saw floats there) that gets ints:
# items of a list of ints, of a tuple, values of a dict. The item used to be
# loaded "as a float, or an int the operation converts": a float in the frame
# at the exits before the operation, so the interpreter went on with a float
# where the program has an int (and with it, a float result of two ints).
# The values are CPython's.


def two_loops(xs, ys):
    s = 0
    for x in xs:
        s += x
    t = 0
    for y in ys:
        t += y
    return [s, t, s + t]


I5 = [1, 2, 3, 4, 5]
F5 = [0.5, 1.5, 2.5, 3.5, 4.5]
I40 = list(range(40))
# The second loop is profiled with floats, the first one asks for the code
# while a list of ints is iterated: the region takes the second list for one
# of ints as well.
assert two_loops(I5, F5) == [15, 12.5, 27.5]
assert two_loops(I5, F5) == [15, 12.5, 27.5]
got = two_loops(I40, I40)
assert got == [780, 780, 1560] and [type(v) for v in got] == [int, int, int], got
got = two_loops(I40, I40)
assert got == [780, 780, 1560] and [type(v) for v in got] == [int, int, int], got
got = two_loops(I5, I5)
assert got == [15, 15, 30] and [type(v) for v in got] == [int, int, int], got
assert two_loops(I5, F5) == [15, 12.5, 27.5]


def tuples(xs, ys):
    s = 0
    for x in xs:
        s += x
    t = 0
    for y in ys:
        t += y
    return [s, t, s + t]


TI = tuple(range(1, 6))
TF = (0.5, 1.5, 2.5, 3.5, 4.5)
TI40 = tuple(range(40))
assert tuples(TI, TF) == [15, 12.5, 27.5]
assert tuples(TI, TF) == [15, 12.5, 27.5]
for _ in range(3):
    got = tuples(TI40, TI40)
    assert got == [780, 780, 1560] and [type(v) for v in got] == [int, int, int], got


def kept(xs, t):
    seen = []
    for y in xs:
        t += y                  # left to the interpreter when t is an int
        seen.append(y)          # the item itself, as the program has it
    return t, seen


F12 = [v + 0.5 for v in range(12)]
I12 = list(range(12))
for _ in range(3):
    assert kept(F12, 0.5) == (72.5, F12)
for _ in range(4):
    total, seen = kept(I12, 0)
    assert total == 66 and type(total) is int, total
    assert seen == I12 and all(type(v) is int for v in seen), seen
total, seen = kept(I12, 0.5)
assert total == 66.5 and seen == I12 and all(type(v) is int for v in seen), (total, seen)


def indexed(xs, n, t):
    for j in range(n):
        t += xs[j]
    return t


for _ in range(3):
    assert indexed(F12, 12, 0.5) == 72.5
for _ in range(4):
    total = indexed(I12, 12, 0)
    assert total == 66 and type(total) is int, total
assert indexed(I12, 12, 0.5) == 66.5


def values(d, keys, t):
    for k in keys:
        t += d[k]
    return t


DF = {k: k + 0.5 for k in range(12)}
DI = {k: k for k in range(12)}
KEYS = list(range(12))
for _ in range(3):
    assert values(DF, KEYS, 0.5) == 72.5
for _ in range(4):
    total = values(DI, KEYS, 0)
    assert total == 66 and type(total) is int, total


def pairs(xs, ys, t):
    for a, b in zip(xs, ys):
        t += a * b
    return t


for _ in range(3):
    assert pairs(F12, F12, 0.5) == 575.5
for _ in range(4):
    total = pairs(I12, I12, 0)
    assert total == 506 and type(total) is int, total


def negated(xs, t):
    for y in xs:
        t += -y
    return t


for _ in range(3):
    assert negated(F12, 0.5) == -71.5
for _ in range(4):
    total = negated(I12, 0)
    assert total == -66 and type(total) is int, total

print('ok')
