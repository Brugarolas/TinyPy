# range() feeding a function's loop runs natively: the loop's region is
# entered at the call, through a prologue that computes the count, and when
# nothing else reads the iterator the iterator is never built. Any check that
# fails there (arguments, a rebound range, hoisted guards) restarts the
# interpreter at the call. Arguments vary so that calls are not memoized.


def ref_sum(start, stop, step):
    s = 0
    i = start
    if step > 0:
        while i < stop:
            s += i
            i += step
    else:
        while i > stop:
            s += i
            i += step
    return s


def one(n, k):
    s = k
    for i in range(n):
        s += i
    return s


for k in range(300):
    n = k % 13 - 2  # negative, empty and positive counts
    assert one(n, k) == k + ref_sum(0, n, 1), (n, k)


def two(a, b, k):
    s = k
    for i in range(a, b):
        s += i * 3
    return s


for k in range(300):
    a = k % 7 - 3
    b = k % 11 - 2
    assert two(a, b, k) == k + 3 * ref_sum(a, b, 1), (a, b, k)


def stepped(a, b, c, k):
    s = k
    for i in range(a, b, c):
        s += i
    return s


steps = [1, 2, 3, -1, -2, 5, -7]
for k in range(400):
    c = steps[k % len(steps)]
    a = k % 9 - 4
    b = (k * 7) % 23 - 11
    assert stepped(a, b, c, k) == k + ref_sum(a, b, c), (a, b, c, k)


def const_step(n, k):
    s = 0
    for i in range(k & 3, n, 2):
        s += i
    return s


for k in range(300):
    n = k % 17
    assert const_step(n, k) == ref_sum(k & 3, n, 2), (n, k)

# A zero step raises at the call, compiled or not.
for k in range(50):
    try:
        stepped(0, 10, 0, k)
        assert False
    except ValueError:
        pass
assert stepped(0, 10, 3, 1) == 1 + 0 + 3 + 6 + 9

# Arguments that are not ints: the interpreter's error, or bools as ints.
for k in range(50):
    try:
        one(2.5, k)
        assert False
    except TypeError:
        pass


# Bools: TinyPy's range() rejects them where CPython takes them as ints;
# compiled calls agree with whichever the interpreter does.
def outcome(f, *args):
    try:
        return f(*args)
    except TypeError:
        return "TypeError"


first = (outcome(one, True, 5), outcome(two, False, True, 1))
assert first in ((5, 1), ("TypeError", "TypeError")), first
for k in range(30):
    assert (outcome(one, True, 5), outcome(two, False, True, 1)) == first
for k in range(50):
    assert one(k % 6, k) == k + ref_sum(0, k % 6, 1)

# Near the ends of the int range (the step past the last value is not taken).
top = 9223372036854775807
bottom = -9223372036854775807
for k in range(100):
    assert stepped(top - 10 - k % 3, top, 4, 0) == ref_sum(top - 10 - k % 3, top, 4), k
    assert stepped(bottom + 9 + k % 3, bottom, -4, 0) == ref_sum(bottom + 9 + k % 3, bottom, -4), k


# The loop variable after the loop: its last value, untouched when empty.
def last(n):
    i = -1
    t = 0
    for i in range(n):
        t += i
    return i, t


for k in range(200):
    n = k % 6
    assert last(n) == (n - 1 if n > 0 else -1, ref_sum(0, n, 1)), n


# Leaving the loop: return, break, an exception.
def find(n, x):
    for i in range(n):
        if i * i >= x:
            return i
    return -1


def ref_find(n, x):
    i = 0
    while i < n:
        if i * i >= x:
            return i
        i += 1
    return -1


def brk(n, x):
    t = 0
    for i in range(n):
        if i == x:
            break
        t += i
    return t


def boom(n, z):
    t = 0
    for i in range(n):
        t += 10 // (i - z)
    return t


def ref_boom(n, z):
    t = 0
    i = 0
    while i < n:
        t += 10 // (i - z)
        i += 1
    return t


for k in range(300):
    n = k % 20
    x = k % 50
    assert find(n, x) == ref_find(n, x), (n, x)
    assert brk(n, x % 7) == ref_sum(0, min(n, x % 7), 1), (n, x)
    z = k % 9
    try:
        r = boom(n, z)
    except ZeroDivisionError:
        r = None
    try:
        e = ref_boom(n, z)
    except ZeroDivisionError:
        e = None
    assert r == e, (n, z, r, e)


# Nested loops: entered at the outer call; a long run also compiles at the
# inner header (a side entry), where the outer iterator is a real object.
def nested(n, m, k):
    s = k
    for i in range(n):
        for j in range(m):
            s += i ^ j
    return s


def ref_nested(n, m, k):
    s = k
    i = 0
    while i < n:
        j = 0
        while j < m:
            s += i ^ j
            j += 1
        i += 1
    return s


for k in range(300):
    n = k % 5
    m = (k // 5) % 4
    assert nested(n, m, k) == ref_nested(n, m, k), (n, m, k)
assert nested(300, 300, 1) == ref_nested(300, 300, 1)
for k in range(100):
    assert nested(k % 4, 3, k) == ref_nested(k % 4, 3, k), k


# A guard hoisted out of the loop fails on a later call: the interpreter
# restarts at the call (it would find no iterator at the loop header).
class P:
    def __init__(self, x):
        self.x = x

    def __lt__(self, other):
        return self.x < other.x


def compares(a, b, n):
    c = 0
    for i in range(n):
        if a < b:
            c += 1
    return c


for k in range(60):
    assert compares(P(1), P(2), k % 9) == k % 9
    assert compares(P(3), P(2), k % 9) == 0
assert compares(P(1.5), P(2), 7) == 7
assert compares(P(2), P(1.5), 7) == 0
assert compares(P("a"), P("b"), 5) == 5
for k in range(30):
    assert compares(P(1), P(2), k % 9) == k % 9


# The iterator read by something else: built by the prologue, then stepped.
def shared(n, k):
    it = iter(range(n))
    s = k
    for i in it:
        s += i
    return s


for k in range(200):
    assert shared(k % 9, k) == k + ref_sum(0, k % 9, 1)


# An exit inside the body (a float where ints were seen): the interpreter goes
# on from the next value, with an iterator made for it on the way out.
def total(n, vals):
    t = 0
    for i in range(n):
        t += vals[i]
    return t


def rows_total(rows, vals):
    t = 0
    for r in range(rows):
        for c in range(len(vals)):
            t += vals[c] * (r + 1)
    return t


ints = list(range(12))
for k in range(200):
    assert total(k % 12, ints) == ref_sum(0, k % 12, 1), k
    assert rows_total(k % 3, ints[: k % 5]) == (ref_sum(0, k % 5, 1) * ref_sum(1, k % 3 + 1, 1)), k
mixed = [0, 1, 2, 3.5, 4, 5, 6, 7.25, 8, 9, 10, 11]
assert total(12, mixed) == 66.75
assert total(5, mixed) == 10.5
assert rows_total(2, mixed) == 66.75 * 3
for k in range(100):
    assert total(k % 12, ints) == ref_sum(0, k % 12, 1), k


# The loop variable after the loop: short calls (the call that compiles it
# goes on at the header), then long ones through the range() call.
def last_long(n, k):
    i = k
    t = 0
    for i in range(n):
        t += i & 3
    return i, t


for k in range(200):
    n = k % 4
    assert last_long(n, k) == (n - 1 if n > 0 else k, ref_sum(0, n, 1)), (n, k)
assert last_long(100000, 3) == (99999, 150000)
assert last_long(0, 7) == (7, 0)
assert last_long(100001, 3) == (100000, 150000)


# A long first call compiles without the prologue (the call's cost is noise
# there); the calls after it are right all the same.
def first_long(n, k):
    t = k
    for i in range(n):
        t += i & 7
    return t, i


def ref_first(n, k):
    t = k
    j = 0
    while j < n:
        t += j & 7
        j += 1
    return t, n - 1


assert first_long(50000, 1) == ref_first(50000, 1)
for k in range(100):
    n = k % 5 + 1
    assert first_long(n, k) == ref_first(n, k), (n, k)


# A module global named range shadows the builtin: the compiled loops call it.
def rebound(n, k):
    s = k
    for i in range(n):
        s += i
    return s


for k in range(200):
    assert rebound(k % 10, k) == k + ref_sum(0, k % 10, 1)

calls = []


def fake_range(n):
    calls.append(n)
    return [10, 20, 30][:n] if n <= 3 else [1]


range = fake_range
assert rebound(2, 0) == 30
assert rebound(5, 1) == 2
assert calls == [2, 5]
del range
assert rebound(4, 0) == 6
for k in range(100):
    assert rebound(k % 10, k) == k + ref_sum(0, k % 10, 1)

print("ok")
