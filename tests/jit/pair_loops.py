"""`for i, x in enumerate(xs)`, `for a, b in zip(xs, ys)` and
`for i, (a, b) in enumerate(zip(xs, ys))` in compiled code.

Over lists these loops run in registers: no tuple per step, and inside another
loop no iterator objects either. What they do must not change: the values,
the state the iterators are left in (when the program still holds them),
lists that change while they are iterated, loops left early, other iterables
arriving at the same loop.
"""


def enum_sum(xs):
    t = 0
    for i, x in enumerate(xs):
        t += i * x
    return t


def zip_sum(xs, ys):
    t = 0
    for a, b in zip(xs, ys):
        t += a * b
    return t


def enum_zip_sum(xs, ys):
    t = 0
    for i, (a, b) in enumerate(zip(xs, ys)):
        t += i * a + b
    return t


N = 3000
ints = list(range(N))
floats = [i * 0.5 for i in range(N)]
mixed = [i if i % 3 else float(i) for i in range(N)]
E = sum(i * i for i in range(N))
for _ in range(6):
    assert enum_sum(ints) == E
    assert enum_sum(floats) == E * 0.5
    assert enum_sum(mixed) == E
    assert zip_sum(ints, ints) == E
    assert zip_sum(ints, floats) == E * 0.5
    assert zip_sum(floats, mixed) == E * 0.5
    assert enum_zip_sum(ints, ints) == E + sum(ints)
    assert enum_zip_sum(floats, ints) == E * 0.5 + sum(ints)
    assert enum_zip_sum(mixed, floats) == E + sum(floats)

# the same loops over other things
for _ in range(3):
    assert enum_sum(tuple(ints)) == E
    assert enum_sum(range(N)) == E
    assert enum_sum(iter(ints)) == E
    assert zip_sum(tuple(ints), ints) == E
    assert zip_sum(ints, range(N)) == E
    assert zip_sum(range(N), range(N)) == E
    assert enum_zip_sum(range(N), ints) == E + sum(ints)
    assert enum_sum([]) == 0 and zip_sum([], ints) == 0 and zip_sum(ints, []) == 0
    assert enum_sum(ints) == E and zip_sum(ints, ints) == E


# --- objects, strings, None: copied, not numbers ---
def pairs_of(xs, ys):
    out = []
    for a, b in zip(xs, ys):
        out.append((a, b))
    return out


def numbered(xs):
    out = []
    for i, x in enumerate(xs):
        out.append((i, x))
    return out


def numbered_pairs(xs, ys):
    out = []
    for i, (a, b) in enumerate(zip(xs, ys)):
        out.append((i, a, b))
    return out


names = ['n%d' % i for i in range(500)]
things = [None, 'a', 2, 3.5, (1, 2), [3]] * 80
for _ in range(5):
    assert pairs_of(names, things) == list(zip(names, things))
    assert numbered(things) == list(enumerate(things))
    assert numbered_pairs(names, ints) == [(i, 'n%d' % i, i) for i in range(500)]
    assert numbered([True, False] * 300)[5] == (5, False)
    assert pairs_of([True] * 400, floats)[399] == (True, 199.5)


# --- different lengths; the iterators afterwards ---
def zip_count(xs, ys):
    n = 0
    for a, b in zip(xs, ys):
        n += 1
    return n


short = ints[:1000]
for _ in range(5):
    assert zip_count(ints, short) == 1000
    assert zip_count(short, ints) == 1000
    assert zip_count(ints, ints[1:]) == N - 1


def drain_first(xs, ys):
    """zip takes an item of its first iterator before it finds the second empty."""
    it = iter(xs)
    n = 0
    for a, b in zip(it, ys):
        n += a - b
    return n, list(it)


def drain_second(xs, ys):
    it = iter(ys)
    n = 0
    for a, b in zip(xs, it):
        n += 1
    return n, list(it)


for _ in range(5):
    assert drain_first(ints[:2000], ints[:1500]) == (0, ints[1501:2000])
    assert drain_first(ints[:1500], ints[:2000]) == (0, [])
    assert drain_first(ints[:1500], ints[:1500]) == (0, [])
    assert drain_second(ints[:1500], ints[:2000]) == (1500, ints[1500:2000])
    assert drain_second(ints[:2000], ints[:1500]) == (1500, [])


def keep_zip(xs, ys, stop):
    z = zip(xs, ys)
    t = 0
    for a, b in z:
        t += a + b
        if a == stop:
            break
    return t, next(z, 'end'), next(z, 'end')


def keep_enum(xs, stop, start):
    e = enumerate(xs, start)
    t = 0
    for i, x in e:
        t += i
        if x == stop:
            break
    return t, next(e, 'end'), next(e, 'end')


def keep_enum_zip(xs, ys, stop):
    e = enumerate(zip(xs, ys))
    t = 0
    for i, (a, b) in e:
        t += i + a - b
        if a == stop:
            break
    return t, next(e, 'end')


for _ in range(5):
    assert keep_zip(ints, ints, 1200) == (1201 * 1200, (1201, 1201), (1202, 1202))
    assert keep_zip(ints, ints, -1) == (N * (N - 1), 'end', 'end')
    assert keep_zip(ints, ints[:10], -1) == (90, 'end', 'end')
    assert keep_enum(ints, 1200, 0) == (1201 * 600, (1201, 1201), (1202, 1202))
    assert keep_enum(ints, 1200, 7) == (1201 * 600 + 7 * 1201, (1208, 1201), (1209, 1202))
    assert keep_enum(ints, -1, 3) == (N * (N - 1) // 2 + 3 * N, 'end', 'end')
    assert keep_enum_zip(ints, ints, 1500) == (1501 * 750, (1501, (1501, 1501)))
    assert keep_enum_zip(ints, ints, -1) == (N * (N - 1) // 2, 'end')


# one iterator given twice is consumed twice a step
def halves(xs):
    it = iter(xs)
    out = 0
    for a, b in zip(it, it):
        out += b - a
    return out


for _ in range(5):
    assert halves(ints) == N // 2
    assert halves(ints[:-1]) == (N - 1) // 2


def strict(xs, ys):
    n = 0
    for a, b in zip(xs, ys, strict=True):
        n += 1
    return n


for _ in range(4):
    assert strict(ints, ints) == N
    try:
        strict(ints, short)
        assert False
    except ValueError:
        pass


def enum_from(xs, start):
    t = 0
    for i, x in enumerate(xs, start):
        t += i - x
    return t


for _ in range(5):
    assert enum_from(ints, 0) == 0
    assert enum_from(ints, 10) == 10 * N
    assert enum_from(ints, -4) == -4 * N
big = 2 ** 63 - 2
assert [i for i, x in enumerate('abcd', big)] == [big, big + 1, big + 2, big + 3]


def enum_big(xs, start):
    out = 0
    for i, x in enumerate(xs, start):
        out = i
    return out


for _ in range(4):
    assert enum_big(ints, 5) == N + 4
assert enum_big(ints, big) == big + N - 1


# --- the lists change while they are iterated ---
def grow(xs):
    n = 0
    for i, x in enumerate(xs):
        n += 1
        if x < 100:
            xs.append(1000 + x)
    return n


def shrink(xs, ys):
    n = 0
    for a, b in zip(xs, ys):
        n += 1
        if a % 2 == 0 and len(ys) > 3:
            ys.pop()
    return n


def rewrite(xs, ys):
    t = 0
    for i, (a, b) in enumerate(zip(xs, ys)):
        if i + 1 < len(ys):
            ys[i + 1] = a + 1
        t += b
    return t


for _ in range(5):
    assert grow(list(range(1500))) == 1600
    assert shrink(list(range(2000)), list(range(2000))) == 1333
    assert rewrite(list(range(1500)), [0] * 1500) == sum(range(1500))


# --- loops left early, and gone back into ---
def first_over(xs, ys, limit):
    for i, (a, b) in enumerate(zip(xs, ys)):
        if a + b > limit:
            return i
    return -1


def find_pair(xs, ys, key):
    for a, b in zip(xs, ys):
        if a == key:
            return b
    return None


def continues(xs):
    t = 0
    for i, x in enumerate(xs):
        if x % 3 == 0:
            continue
        t += i
    return t


for _ in range(5):
    assert first_over(ints, ints, 2001) == 1001
    assert first_over(ints, ints, 10 ** 9) == -1
    assert find_pair(ints, floats, 2500) == 1250.0
    assert find_pair(ints, floats, -5) is None
    assert continues(ints) == sum(i for i in range(N) if i % 3)


def raises_inside(xs, ys):
    t = 0
    try:
        for a, b in zip(xs, ys):
            t += a // b
    except ZeroDivisionError:
        return -t
    return t


assert raises_inside(ints[1:], ints[1:]) == N - 1
for _ in range(4):
    assert raises_inside(ints[1:], ints[1:1000] + [0] + ints[1:]) == -999


def type_changes(xs):
    """A loop compiled for ints meets other values: the step is redone as it is."""
    t = 0
    for i, x in enumerate(xs):
        t = t + x * 2
    return t


for _ in range(5):
    assert type_changes(ints) == N * (N - 1)
assert type_changes(ints[:1500] + [0.5] + ints[:1500]) == 1500 * 1499 * 2 + 1.0
assert type_changes([0.25] * 8) == 4.0
assert type_changes([True, 3]) == 8


# --- nested: the inner loops have no iterator objects at all ---
def grid_sum(rows):
    t = 0
    for r, row in enumerate(rows):
        for c, v in enumerate(row):
            t += r * c + v
    return t


def dot_rows(rows, weights):
    out = []
    for row in rows:
        acc = 0
        for v, w in zip(row, weights):
            acc += v * w
        out.append(acc)
    return out


def grid_pairs(rows, cols):
    t = 0
    for row in rows:
        for j, (v, w) in enumerate(zip(row, cols)):
            t += (v - w) * j
    return t


rows = [[r * 10 + c for c in range(12)] for r in range(300)]
weights = list(range(12))
for _ in range(6):
    assert grid_sum(rows) == sum(r * c + r * 10 + c for r in range(300) for c in range(12))
    assert dot_rows(rows, weights) == [sum((r * 10 + c) * c for c in range(12)) for r in range(300)]
    assert grid_pairs(rows, weights) == sum((r * 10) * j for r in range(300) for j in range(12))
ragged = [list(range(k % 7)) for k in range(900)]
for _ in range(5):
    assert grid_sum(ragged) == sum(r * c + c for r in range(900) for c in range(r % 7))
    assert dot_rows(ragged, weights) == [sum(c * c for c in range(k % 7)) for k in range(900)]
mixed_rows = [[1, 2, 3], (4, 5, 6), range(3), [7.5], 'ab'] * 60
def count_cells(rows):
    n = 0
    for r, row in enumerate(rows):
        for c, v in enumerate(row):
            n += 1
    return n
for _ in range(5):
    assert count_cells(mixed_rows) == 60 * 12


def inner_break(rows, key):
    found = []
    for r, row in enumerate(rows):
        for c, v in enumerate(row):
            if v == key:
                found.append((r, c))
                break
    return found


for _ in range(5):
    assert inner_break(rows, 55) == [(5, 5)]
    assert inner_break([[1, 2, 1]] * 400, 1) == [(r, 0) for r in range(400)]


# --- the names are looked up when the loop runs ---
def custom(xs):
    t = 0
    for i, x in enumerate(xs):
        t += i + x
    return t


for _ in range(5):
    assert custom(ints) == N * (N - 1)
saved = enumerate
enumerate = lambda xs: [(100, x) for x in xs]
assert custom(ints) == 100 * N + sum(ints)
enumerate = saved
assert custom(ints) == N * (N - 1)
saved_zip = zip
zip = lambda a, b: [(1, 1)] * 5
assert zip_sum(ints, ints) == 5
zip = saved_zip
assert zip_sum(ints, ints) == E


# --- collections while the loops run ---
import gc


def churn(xs, ys):
    keep = []
    for i, (a, b) in enumerate(zip(xs, ys)):
        t = (i, str(a), [b])
        if i % 251 == 0:
            keep.append(t)
    return keep


for _ in range(4):
    kept = churn(ints, floats)
    gc.collect()
    assert [k[0] for k in kept] == list(range(0, N, 251))
    assert all(k[1] == str(k[0]) and k[2] == [k[0] * 0.5] for k in kept)


# --- inner loops without iterators, left in the middle ---
# A value of another type, an exception or a break inside such a loop hands it
# to the interpreter: the iterators are made then, where the loop stands.
def grid_total(rows, cols):
    t = 0
    for row in rows:
        for j, (v, w) in enumerate(zip(row, cols)):
            t = t + v * w + j
    return t


def grid_enum_total(rows):
    t = 0
    for row in rows:
        for j, v in enumerate(row):
            t = t + v * j
    return t


def grid_zip_total(rows, cols):
    t = 0
    for row in rows:
        for v, w in zip(row, cols):
            t = t + v * w
    return t


int_rows = [[r + c for c in range(8)] for r in range(400)]
cols = list(range(8))
T = sum((r + c) * c + c for r in range(400) for c in range(8))
TE = sum((r + c) * c for r in range(400) for c in range(8))
for _ in range(6):
    assert grid_total(int_rows, cols) == T
    assert grid_enum_total(int_rows) == TE
    assert grid_zip_total(int_rows, cols) == TE
# one row of floats in the middle, one with a float inside, a longer and a shorter one
odd_rows = int_rows[:200] + [[0.5] * 8, [1, 2, 3.5, 4, 5, 6, 7, 8], list(range(20)), [7], []] + int_rows[200:]
extra = sum(0.5 * c + c for c in range(8)) + sum(v * c + c for c, v in enumerate([1, 2, 3.5, 4, 5, 6, 7, 8])) \
    + sum(c * c + c for c in range(8)) + 0
extra_e = sum(0.5 * c for c in range(8)) + sum(v * c for c, v in enumerate([1, 2, 3.5, 4, 5, 6, 7, 8])) \
    + sum(c * c for c in range(20)) + 0
extra_z = sum(0.5 * c for c in range(8)) + sum(v * c for c, v in enumerate([1, 2, 3.5, 4, 5, 6, 7, 8])) \
    + sum(c * c for c in range(8)) + 0
for _ in range(4):
    assert grid_total(odd_rows, cols) == T + extra
    assert grid_enum_total(odd_rows) == TE + extra_e
    assert grid_zip_total(odd_rows, cols) == TE + extra_z
    assert grid_total(int_rows, cols) == T
# rows that are not lists at all
other_rows = int_rows[:100] + [tuple(range(8)), range(8), iter(list(range(8)))] + int_rows[100:]
for _ in range(3):
    got = grid_enum_total(int_rows[:100] + [tuple(range(8)), range(8), iter(list(range(8)))] + int_rows[100:])
    assert got == TE + 3 * sum(c * c for c in range(8))
# the second list of every zip changes kind
for _ in range(3):
    assert grid_zip_total(int_rows, [float(c) for c in cols]) == TE
    assert grid_zip_total(int_rows, tuple(cols)) == TE
    assert grid_zip_total(int_rows, cols[:3]) == sum((r + c) * c for r in range(400) for c in range(3))
    assert grid_zip_total(int_rows, cols) == TE


def grid_div(rows, cols):
    t = 0
    done = 0
    for row in rows:
        try:
            for v, w in zip(row, cols):
                t += v // w
                done += 1
        except ZeroDivisionError:
            t -= 1
    return t, done


ones = [1, 2, 3, 4, 5, 6, 7, 8]
for _ in range(5):
    assert grid_div(int_rows, ones) == (sum((r + c) // (c + 1) for r in range(400) for c in range(8)), 3200)
    assert grid_div(int_rows, [1, 2, 0, 4, 5, 6, 7, 8]) == \
        (sum((r + c) // (c + 1) for r in range(400) for c in range(2)) - 400, 800)


def grid_find(rows, cols, key):
    hits = []
    for r, row in enumerate(rows):
        for j, (v, w) in enumerate(zip(row, cols)):
            if v + w == key:
                hits.append((r, j))
                break
        else:
            hits.append((r, -1))
    return hits


for _ in range(5):
    found = grid_find(int_rows, cols, 20)
    assert found[:8] == [(r, -1) for r in range(6)] + [(6, 7), (7, -1)] and len(found) == 400
    assert found[12] == (12, 4) and found[21] == (21, -1) and found[20] == (20, 0)


def grid_keep(rows, cols):
    """The zip is kept past its loop: a real object, stepped by the loop."""
    rest = []
    for row in rows:
        z = zip(row, cols)
        for v, w in z:
            if w == 2:
                break
        rest.append(next(z, None))
    return rest


for _ in range(4):
    assert grid_keep(int_rows, cols) == [(r + 3, 3) for r in range(400)]


def grid_grow(rows):
    n = 0
    for row in rows:
        for j, v in enumerate(row):
            n += 1
            if j == 0 and len(row) < 12:
                row.append(v)
    return n


for _ in range(3):
    fresh = [[c for c in range(4)] for _ in range(500)]
    assert grid_grow(fresh) == 500 * 5
    assert grid_grow(fresh) == 500 * 6


def grid_alloc(rows, cols):
    out = []
    for row in rows:
        for j, (v, w) in enumerate(zip(row, cols)):
            if (v + j) % 97 == 0:
                out.append((j, v, [w]))
    return out


for _ in range(4):
    got = grid_alloc(int_rows, cols)
    gc.collect()
    assert got == [(j, r + j, [j]) for r in range(400) for j in range(8) if (r + 2 * j) % 97 == 0]
