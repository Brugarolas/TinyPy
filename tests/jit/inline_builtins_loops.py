# Inlined callees calling builtins (len, abs, min, max, range), comparing with
# `is`, iterating with `for` over ranges, lists and tuples, and writing the
# heap inside loops. Writes in a loop are performed immediately; a failed
# speculation after them resumes the callee in the interpreter where it
# stopped (rebuilding its frame, iterators included), so every effect happens
# exactly once.


# --- is / is not ----------------------------------------------------------

class Box:
    def __init__(self, v):
        self.v = v

    def same(self, other):
        return self is other

    def none_or(self, default):
        if self.v is None:
            return default
        return self.v

    def not_none(self):
        return self.v is not None


def identities(boxes, n):
    t = 0
    for i in range(n):
        b = boxes[i % len(boxes)]
        if b.same(boxes[0]):
            t += 100
        t += b.none_or(7)
        if b.not_none():
            t += 1
    return t


boxes = [Box(1), Box(None), Box(3)]
expected = 0
for i in range(600):
    b = boxes[i % 3]
    expected += (100 if b is boxes[0] else 0) + (7 if b.v is None else b.v) + (1 if b.v is not None else 0)
assert identities(boxes, 600) == expected


def is_values(pairs, n):
    t = 0
    for _ in range(n):
        for a, b in pairs:
            if a is b:
                t += 1
            if a is not b:
                t += 10
    return t


nan = float('nan')
s1 = 'abc'
obj = Box(0)
pairs = [(1, 1), (1, 2), (1, 1.0), (True, True), (True, 1), (None, None), (obj, obj), (obj, Box(0)),
         (nan, nan), (2.5, 2.5), (s1, s1), (len, len), (len, abs), (..., ...)]
ref = 0
for a, b in pairs:
    ref += (1 if a is b else 0) + (10 if a is not b else 0)
assert is_values(pairs, 50) == 50 * ref


# --- builtins inside inlined callees -----------------------------------------

class Stats:
    def __init__(self, items):
        self.items = items

    def size(self):
        return len(self.items)

    def spread(self, a, b):
        return abs(a - b)

    def clip(self, v, lo, hi):
        return max(lo, min(v, hi))


def use_stats(st, values, n):
    t = 0
    for i in range(n):
        v = values[i % len(values)]
        t += st.size() + st.spread(v, 3) + st.clip(v, -2, 5)
    return t


def use_stats_reference(st, values, n):
    t = 0
    for i in range(n):
        v = values[i % len(values)]
        t += len(st.items) + abs(v - 3) + max(-2, min(v, 5))
    return t


st = Stats([1, 2, 3, 4])
ints = [-10, -1, 0, 3, 4, 9, 100]
assert use_stats(st, ints, 700) == use_stats_reference(st, ints, 700)
floats = [-2.5, 0.5, 3.25, 7.75]
assert use_stats(st, floats, 400) == use_stats_reference(st, floats, 400)
mixed = [1, 2.5, -3, 6.0]
assert use_stats(st, mixed, 400) == use_stats_reference(st, mixed, 400)
st.items = (1, 2)      # len() of a tuple
assert use_stats(st, ints, 70) == use_stats_reference(st, ints, 70)


def pick(a, b):
    return min(a, b), max(a, b)


def picks(pairs, n):
    out = []
    for _ in range(n):
        for a, b in pairs:
            out.append(pick(a, b))
    return out


pp = [(1, 1.0), (1.0, 1), (2, 1), (nan, 1.0), (1.0, nan), (-0.0, 0.0), (3, 3)]
got = picks(pp, 30)
want = [(min(a, b), max(a, b)) for a, b in pp] * 30
assert len(got) == len(want)
for g, w in zip(got, want):
    assert repr(g) == repr(w), (g, w)
    assert type(g[0]) is type(w[0]) and type(g[1]) is type(w[1])


def magnitude(v):
    return abs(v)


def magnitudes(values, n):
    t = 0
    for _ in range(n):
        for v in values:
            t += magnitude(v)
    return t


min_int = -9223372036854775807 - 1
assert magnitudes([-3, 4, -5.5], 200) == 200 * 12.5
r = magnitudes([min_int + 1], 50)
assert r == 50 * 9223372036854775807


# --- for loops inside inlined callees ------------------------------------------

class Ranges:
    def __init__(self, data):
        self.data = data

    def total(self, n):
        s = 0
        for i in range(n):
            s += i
        return s

    def stepped(self, a, b):
        s = 0
        for i in range(a, b, 3):
            s += i
        for i in range(b, a, -2):
            s -= i
        return s

    def items_sum(self):
        s = 0
        for v in self.data:
            s += v
        return s

    def first_negative(self):
        for i in range(len(self.data)):
            if self.data[i] < 0:
                return i
        return -1

    def skip_odd(self):
        s = 0
        for v in self.data:
            if v % 2:
                continue
            if v > 50:
                break
            s += v
        return s


def run_ranges(rg, n):
    t = 0
    for k in range(n):
        t += rg.total(k % 30) + rg.stepped(k % 7, k % 13 + 10) + rg.items_sum()
        t += rg.first_negative() + rg.skip_odd()
    return t


def ranges_reference(rg, n):
    t = 0
    for k in range(n):
        a, b = k % 7, k % 13 + 10
        t += sum(list(range(k % 30))) + sum(list(range(a, b, 3))) - sum(list(range(b, a, -2)))
        t += sum(rg.data)
        neg = [i for i in range(len(rg.data)) if rg.data[i] < 0]
        t += neg[0] if neg else -1
        s = 0
        for v in rg.data:
            if v % 2:
                continue
            if v > 50:
                break
            s += v
        t += s
    return t


rg = Ranges([4, 8, 3, 60, 2, -1, 10])
assert run_ranges(rg, 300) == ranges_reference(rg, 300)
rg.data = (2, 4, 6, 8)
assert run_ranges(rg, 100) == ranges_reference(rg, 100)
rg.data = [1.5, 2.5, -0.5]
assert run_ranges(rg, 50) == ranges_reference(rg, 50)


# --- heap writes inside loops of inlined callees ----------------------------------

class Grid:
    def __init__(self, n):
        self.cells = [0] * n
        self.writes = 0

    def fill(self, v):
        for i in range(len(self.cells)):
            self.cells[i] = v + i
            self.writes = self.writes + 1
        return self.writes

    def scale(self, k):
        for i in range(len(self.cells)):
            self.cells[i] = self.cells[i] * k
        return self.cells[0]

    def copy_from(self, src):
        i = 0
        for v in src:
            self.cells[i] = v
            i += 1
        return i


def run_grid(g, n):
    t = 0
    for k in range(n):
        t += g.fill(k)
        t += g.scale(2)
    return t


def grid_reference(cells, n):
    cells = list(cells)
    writes = 0
    t = 0
    for k in range(n):
        for i in range(len(cells)):
            cells[i] = k + i
            writes += 1
        t += writes
        for i in range(len(cells)):
            cells[i] = cells[i] * 2
        t += cells[0]
    return t, cells, writes


g = Grid(6)
want_t, want_cells, want_writes = grid_reference(g.cells, 200)
assert run_grid(g, 200) == want_t
assert g.cells == want_cells and g.writes == want_writes

# A type change in the middle of a loop with writes: the check fails after some
# items were written; the interpreter continues from that item.
g2 = Grid(5)
for _ in range(100):
    g2.scale(1)
g2.cells = [1, 2, 3.5, 4, 5]
assert g2.scale(2) == 2 and g2.cells == [2, 4, 7.0, 8, 10]


def run_scale(g, n, k):
    r = 0
    for _ in range(n):
        r = g.scale(k)
    return r


g3 = Grid(4)
g3.cells = [1, 2, 3, 4]
assert run_scale(g3, 100, 1) == 1
g3.cells = [1, 2, 'x', 4]          # str * int inside the loop: resumed, then a str result
run_scale(g3, 1, 2)
assert g3.cells == [2, 4, 'xx', 8]

# Overflow in the middle of the loop: the multiplication itself resumes (and
# computes whatever the engine's integers give).
huge = 2 ** 62
g3.cells = [1, huge, 3, 4]
run_scale(g3, 1, 4)
assert g3.cells == [4, huge * 4, 12, 16]

# An exception after writes: the earlier writes stay, the error propagates.
g4 = Grid(4)
for _ in range(100):
    g4.copy_from([1, 2, 3, 4])
try:
    g4.copy_from([9, 8, 7, 6, 5])     # IndexError at the fifth item
    assert False
except IndexError:
    pass
assert g4.cells == [9, 8, 7, 6]

# Longer than the inlined iteration budget, with writes: resumed mid-loop.
big = Grid(70000)
for _ in range(3):
    big.fill(1)
assert big.cells[-1] == 70000 and big.writes == 3 * 70000


# Constant indices from the end (a pending write and a read).
class Tail:
    def __init__(self):
        self.items = [0, 0, 0]

    def set_last(self, v):
        self.items[-1] = v
        self.items[-3] = v + 1
        return v * 2

    def last(self):
        return self.items[-1] + self.items[-2]


def run_tail(t, n):
    r = 0
    for k in range(n):
        r += t.set_last(k) + t.last()
    return r


tl = Tail()
assert run_tail(tl, 200) == sum([3 * k for k in range(200)]) and tl.items == [200, 0, 199]
tl.items = [5]                      # -3 is out of range now: IndexError from the original call
try:
    run_tail(tl, 1)
    assert False
except IndexError:
    pass
assert tl.items == [0]              # the first write happened, like in the interpreter


# Nested loops inside the inlined callee, with and without writes.
class Matrix:
    def __init__(self, rows, cols):
        self.rows = rows
        self.cols = cols
        self.data = [0] * (rows * cols)

    def trace_sum(self, k):
        s = 0
        for i in range(self.rows):
            for j in range(self.cols):
                if i == j:
                    s += k
                else:
                    s += i - j
        return s

    def fill_rows(self, base):
        for i in range(self.rows):
            j = 0
            while j < self.cols:
                self.data[i * self.cols + j] = base + i * j
                j += 1
        return self.data[-1]

    def find(self, v):
        for i in range(self.rows):
            for j in range(self.cols):
                if self.data[i * self.cols + j] == v:
                    return i * 100 + j
        return -1


def run_matrix(m, n):
    t = 0
    for k in range(n):
        t += m.trace_sum(k % 5) + m.fill_rows(k) + m.find(k + 4)
    return t


def matrix_reference(rows, cols, n):
    t = 0
    data = [0] * (rows * cols)
    for k in range(n):
        s = 0
        for i in range(rows):
            for j in range(cols):
                s += (k % 5) if i == j else i - j
        for i in range(rows):
            for j in range(cols):
                data[i * cols + j] = k + i * j
        found = -1
        for idx in range(rows * cols):
            if data[idx] == k + 4:
                found = (idx // cols) * 100 + idx % cols
                break
        t += s + data[-1] + found
    return t, data


m = Matrix(3, 4)
want_t, want_data = matrix_reference(3, 4, 300)
assert run_matrix(m, 300) == want_t and m.data == want_data


class Acc:
    def __init__(self):
        self.total = 0
        self.history = [0] * 8

    def add_all(self, values):
        for i in range(len(values)):
            self.total = self.total + values[i]
            self.history[i % 8] = self.total
        return self.total


def run_acc(a, rows, n):
    r = 0
    for k in range(n):
        r = a.add_all(rows[k % len(rows)])
    return r


acc = Acc()
rows = [[1, 2, 3], [4, 5], [6]]
assert run_acc(acc, rows, 300) == 100 * 21
assert acc.history[0] == 2100 or acc.history[0] > 0
acc2 = Acc()
rows2 = [[1, 2, 3], [4, huge, huge], [6]]
expected_total = 0
for row in [rows2[0], rows2[1], rows2[2], rows2[0]]:
    for v in row:
        expected_total = expected_total + v
assert run_acc(acc2, rows2, 4) == expected_total
