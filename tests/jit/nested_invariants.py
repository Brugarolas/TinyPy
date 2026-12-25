"""What an inner loop leaves alone, read once per outer iteration.

A hot inner loop is entered both from the outer loop's body and, by the
interpreter, at its own header. What only the inner loop keeps fixed (the
outer loop's object and its fields, a row, a field read into a local before
the loop) is checked and loaded on the way in, not on every iteration. The
checks moved there must leave the loop the way the ones inside did: when the
object changes class or shape, when a field changes type, when the loop does
not run at all.
"""


class P:
    def __init__(self, k, w):
        self.k = k
        self.w = w


class Q:
    def __init__(self, k, w):
        self.w = w      # the same fields in another order: another shape
        self.k = k


def weigh(objs, xs):
    t = 0.0
    for o in objs:
        for x in xs:
            t = t + x * o.k + o.w       # o.k, o.w: fixed in the inner loop
    return t


xs = [float(i % 5) for i in range(40)]
SX = sum(xs)


def expect(objs):
    t = 0.0
    for o in objs:
        for x in xs:
            t = t + x * o.k + o.w
    return t


same = [P(float(i), 0.5) for i in range(600)]
E = sum(SX * float(i) + 40 * 0.5 for i in range(600))
assert abs(weigh(same, xs) - E) < 1e-6 * E
assert weigh(same, xs) == expect(same)
# other classes, shapes and field types arrive at the same loop
mixed = [P(1.5, 0.5)] * 300 + [Q(2.5, 1.0)] * 5 + [P(2, 1)] * 5 + [P(1.5, 0.5)] * 300
assert weigh(mixed, xs) == expect(mixed)
grown = P(1.0, 2.0)
grown.extra = 3
assert weigh([P(1.0, 2.0)] * 200 + [grown] * 3 + [P(1.0, 2.0)] * 200, xs) == SX * 403 + 40 * 2.0 * 403
try:
    weigh([P(1.0, 2.0)] * 300 + [P('a', 2.0)], xs)
    raise AssertionError('float * str')
except TypeError:
    pass
# a field of the wrong type that is never read: the inner loop does not run
assert weigh([P(1.0, 2.0)] * 300 + [P(None, None)] * 3, []) == 0.0


def rows_sum(m, n):
    t = 0
    for i in range(len(m)):
        row = m[i]
        for j in range(n):
            t += row[j] * (j + 1)       # row: fixed in the inner loop
    return t


m = [[r + c for c in range(12)] for r in range(900)]
E = sum((r + c) * (c + 1) for r in range(900) for c in range(12))
for _ in range(3):
    assert rows_sum(m, 12) == E
m2 = [list(r) for r in m]
m2[450] = tuple(m2[450])                 # another container type in the middle
m2[451] = [float(v) for v in m2[451]]    # ...and another item type
assert rows_sum(m2, 12) == E
m2[452] = m2[452][:5]                    # too short: the loop must fail where it did
try:
    rows_sum(m2, 12)
    raise AssertionError('index')
except IndexError:
    pass
assert rows_sum(m2, 5) == sum((r + c) * (c + 1) for r in range(900) for c in range(5))


# A check moved to the way into the inner loop fails there (another container)
# while the accumulator is no longer what the loop's own iterations leave (a
# float where they write ints): the frame the interpreter gets must be the one
# of that way in, not the header's with other values.
def scaled_rows(rows, k):
    t = 0
    for r in range(len(rows)):
        vals = rows[r]
        for c in range(len(vals)):
            t += vals[c] * k
    return t


def scaled_rows_counted(rows, k):
    t = 0
    n = 0
    for vals in rows:
        n += 1
        for c in range(4):
            t += vals[c] * k
    return t, n


ints = [[1, 2, 3, 4]] * 400
assert scaled_rows(ints, 2) == 8000 and scaled_rows_counted(ints, 2) == (8000, 400)
mixed = ([[1, 2, 3, 4]] * 300 + [(1, 2, 3, 4)] * 3 + [[1.5, 2, 3, 4]] * 3 + [[1, 2, 3, 4]] * 300 +
         [(1, 2.5, 3, 4)] * 3 + [[1, 2, 3, 4]] * 50)
E = 2 * (10 * 650 + 10 * 3 + 10.5 * 3 + 10.5 * 3)
assert scaled_rows(mixed, 2) == E and type(scaled_rows(mixed, 2)) is float
assert scaled_rows_counted(mixed, 2) == (E, 659)
assert scaled_rows(mixed, 2.0) == E and scaled_rows_counted(mixed, 2.0) == (E, 659)
assert scaled_rows(ints, 2) == 8000 and type(scaled_rows(ints, 2)) is int


class K:
    def __init__(self, k):
        self.k = k


def scaled_objs(objs, xs):
    t = 0
    for o in objs:
        for x in xs:
            t += x * o.k
    return t


six = [1, 2, 3, 4, 5, 6]
assert scaled_objs([K(2)] * 400, six) == 16800
ks = [K(2)] * 300 + [K(2.5)] * 3 + [K(2)] * 300 + [K(3.5)] * 2 + [K(2)] * 100
E = 21 * (2 * 700 + 2.5 * 3 + 3.5 * 2)
assert scaled_objs(ks, six) == E
assert scaled_objs(ks, [1.0, 2, 3, 4, 5, 6]) == E
assert scaled_objs(ks, six) == E and scaled_objs([K(2)] * 400, six) == 16800


# ---- a field read into a local before the loop that computes with it
class Body:
    def __init__(self, x, v, m):
        self.x = x
        self.v = v
        self.m = m


def pull(bodies, others, dt):
    for b in bodies:
        bx = b.x
        bv = b.v
        bm = b.m
        for o in others:
            d = bx - o
            bv = bv - d * bm * dt
        b.v = bv
        b.x = bx + dt * bv
    return bodies[0].x


def pull_expect(rows, others, dt):
    for r in rows:
        bx, bv, bm = r
        for o in others:
            d = bx - o
            bv = bv - d * bm * dt
        r[1] = bv
        r[0] = bx + dt * bv
    return rows[0][0]


others = [float(i) * 0.25 for i in range(30)]
rows = [[float(i), 0.5, 1.0 + i * 0.01] for i in range(500)]
bodies = [Body(*r) for r in rows]
for _ in range(4):
    assert pull(bodies, others, 0.01) == pull_expect(rows, others, 0.01)
assert [(b.x, b.v) for b in bodies] == [(r[0], r[1]) for r in rows]
# ints where the floats were, then a field that is no number at all
rows = [[float(i), 0.5, 1.0] for i in range(300)] + [[7, 1, 2]] * 4 + [[1.5, 2, 3.0]] * 4
rows = [list(r) for r in rows]
bodies = [Body(*r) for r in rows]
assert pull(bodies, others, 0.5) == pull_expect(rows, others, 0.5)
assert [(b.x, b.v) for b in bodies] == [(r[0], r[1]) for r in rows]
bodies = [Body(float(i), 0.5, 1.0) for i in range(300)] + [Body(1.0, 0.5, 'm')]
try:
    pull(bodies, others, 0.5)
    raise AssertionError('float * str')
except TypeError:
    pass
assert bodies[299].v != 0.5 and bodies[300].v == 0.5 and bodies[300].x == 1.0
# ...which nothing reads when the inner loop is empty
bodies = [Body(float(i), 0.5, 1.0) for i in range(300)] + [Body(1.0, 0.5, 'm')]
assert pull(bodies, [], 0.5) == 0.25
assert bodies[300].x == 1.25 and bodies[300].m == 'm'


def conditional_use(objs, flags):
    t = 0.0
    for o, f in zip(objs, flags):
        k = o.k                  # a number only where it is used as one
        if f:
            for i in range(3):
                t += k * i
        else:
            t += len(str(k))
    return t


objs = [P(2.0, 0)] * 400 + [P('abc', 0)] * 50 + [P(1.0, 0)] * 400
flags = [True] * 400 + [False] * 50 + [True] * 400
assert conditional_use(objs, flags) == 400 * 6.0 + 50 * 3 + 400 * 3.0
