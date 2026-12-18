# Nested scalar banks (hir_ea.c): a tuple built for one component of a tuple,
# list or virtual instance in the same expression is flattened into the bank,
# so `seg[0][1]` or `body.pos[0]` read registers. Every case must behave as if
# the objects existed, nested tuples included.

def segments(n):
    total = 0
    for i in range(n):
        seg = ((i, i + 1), (i * 2, 3))
        total += seg[0][1] + seg[1][0] - seg[1][1]
    return total


def negative(n):
    total = 0
    for i in range(n):
        seg = ((i, 0 - i), 7, (1, 2, i))
        total += seg[-1][-1] * seg[0][-2] + seg[1]
    return total


saved = None


def escapes(n):
    global saved
    total = 0
    for i in range(n):
        seg = ((i, i), (i + 1, 0))
        if i == 2:
            saved = seg
        total += seg[1][0]
    return total


def identity(n):
    hits = 0
    for i in range(n):
        seg = ((i, 1), (2, i))
        if i == 1:
            inner = seg[0]
            hits += (inner is seg[0]) + (seg[0] is seg[0]) + inner[1] * 10
        hits += seg[1][1]
    return hits


def after_loop(n):
    for i in range(n):
        seg = ((i, 'a'), (None, i * 1.5))
        x = seg[0][0]
    return seg, x


def listed(n):
    total = 0
    for i in range(n):
        p = [(i, 1), i, (2, 3)]
        p[1] = p[1] + 10
        total += p[0][0] + p[1] + p[2][1]
    return total, p


def replaced(n):
    total = 0
    for i in range(n):
        p = [(i, 1), 0]
        p[0] = (5, 6)
        total += p[0][1] + p[1]
    return total, p


def out_of_range(n):
    for i in range(n):
        seg = ((i, 1), 2)
        if i == 1:
            return seg[0][2]
    return None


def carried_read(n):
    seg = ((0, 0), 0)
    total = 0
    for i in range(n):
        seg = ((seg[0][0] + 1, i), seg[1] + i)
        total += seg[0][0] + seg[0][1]
    return total, seg


def callee(x):
    return x


def seen_by_locals(n):
    out = []
    for i in range(n):
        seg = ((i, i + 1), i)
        out.append(locals()['seg'])
        out.append(seg[0][1] + seg[1])
    return out


def rebound_by_exec(n):
    total = 0
    for i in range(n):
        seg = ((i, 1), 2)
        callee(0)
        exec('seg = ((100, 100), 100)')
        total += seg[0][1] + seg[1]
    return total


def wide(n):
    total = 0
    for i in range(n):
        w = ((i, i + 1, i + 2), (i + 3, i + 4, i + 5), i + 6)
        total += w[0][2] + w[1][0] - w[2]
    return total


class Body:
    def __init__(self, pos, mass):
        self.pos = pos
        self.mass = mass


def bodies(n):
    total = 0.0
    for i in range(n):
        b = Body((i, i * 2), 0.5)
        total += (b.pos[0] + b.pos[1]) * b.mass
    return total


def body_escapes(n):
    kept = []
    total = 0
    for i in range(n):
        b = Body((i, 0 - i), i)
        if i == 1:
            kept.append(b)
        total += b.pos[1] + b.mass
    return total, [(type(k) is Body, k.pos, k.mass) for k in kept]


def body_seen(n):
    out = []
    for i in range(n):
        b = Body((i, 1), 2)
        c = locals()['b']
        out.append((type(c) is Body, c.pos, c.mass, b.pos[0] + b.mass))
    return out


def body_pos_replaced(n):
    total = 0
    for i in range(n):
        b = Body((i, 1), 2)
        b.pos = (9, 9)
        total += b.pos[0]
    return total


assert segments(10) == 115
assert negative(4) == sum([i * i + 7 for i in range(4)])
assert escapes(5) == 15 and saved == ((2, 2), (3, 0))
assert identity(3) == 2 + 10 + 3
assert after_loop(3) == (((2, 'a'), (None, 3.0)), 2)
assert listed(3) == (sum([2 * i + 13 for i in range(3)]), [(2, 1), 12, (2, 3)])
assert replaced(2) == (12, [(5, 6), 0])
try:
    out_of_range(3)
    raise AssertionError('IndexError expected')
except IndexError:
    pass
assert carried_read(4) == (1 + 0 + 2 + 1 + 3 + 2 + 4 + 3, ((4, 3), 6))
assert seen_by_locals(2) == [((0, 1), 0), 1, ((1, 2), 1), 3]
assert rebound_by_exec(3) == 600  # TinyPy's exec rebinds the caller's locals
assert wide(3) == sum([(i + 2) + (i + 3) - (i + 6) for i in range(3)])
assert bodies(4) == sum([(i + i * 2) * 0.5 for i in range(4)])
assert body_escapes(3) == (0 + 0 + -1 + 1 + -2 + 2, [(True, (1, -1), 1)])
assert body_seen(2) == [(True, (0, 1), 2, 2), (True, (1, 1), 2, 3)]
assert body_pos_replaced(3) == 27

# Tracing started by a call inside the loop.
try:
    import tinypy
    profiling = hasattr(tinypy, 'profiler_begin')
except ImportError:
    profiling = False
if profiling:
    def traced_midway(n):
        total = 0
        for i in range(n):
            seg = ((i, 2), i)
            if i == 1:
                tinypy.profiler_begin()
            total += seg[0][0] * seg[0][1] + seg[1]
        tinypy.profiler_end()
        return total, seg
    assert traced_midway(4) == (18, ((3, 2), 3))
