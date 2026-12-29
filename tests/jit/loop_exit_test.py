"""A range loop tests its count once a trip (jit_opt_thread_headers): the way
round from the body skips the header, whose test the body's own has just
made, and the last trip goes to the exit directly. The values the header's
phis carried then come from new phis at the body's top and at the exit: what
the trips compute, what the code after the loop reads, and what a resume in
the middle of a trip hands the interpreter (a type that changes half way,
a division by zero) must be the current trip's, not the entry's."""


def sums(x, n):
    s = 0
    t = 0.0
    for j in range(n):
        s += x[j]
        t += x[j] * 0.5
    return s, t, j


def sums_ref(x, n):
    s = 0
    t = 0.0
    j = 0
    while j < n:
        s += x[j]
        t += x[j] * 0.5
        j += 1
    return s, t, j - 1


x = list(range(1, 501))
for n in [500, 7, 1]:
    for _ in range(20):
        assert sums(x, n) == sums_ref(x, n), n

# A float half way: the int guard leaves on that trip, with that trip's s.
y = list(x)
y[321] = 2.5
for _ in range(3):
    assert sums(y, 500) == sums_ref(y, 500)
assert sums(x, 500) == sums_ref(x, 500)


# The loop variable and the sums read after the loop, and zero trips.
def last(n, start):
    j = start
    a = 0
    for j in range(n):
        a = a * 3 + j
    return a, j


for n in [300, 300, 0, 2, 0, 1, 300]:
    a = 0
    for k in range(n):
        a = a * 3 + k
    assert last(n, -7) == (a, n - 1 if n else -7), n


# break and continue: more ways out and round.
def walk(x, n, stop_at):
    s = 0
    hits = 0
    for j in range(n):
        if x[j] % 3 == 0:
            continue
        if x[j] == stop_at:
            break
        s += x[j]
        hits += 1
    return s, hits, j


def walk_ref(x, n, stop_at):
    s = 0
    hits = 0
    j = 0
    while j < n:
        if x[j] % 3 == 0:
            j += 1
            continue
        if x[j] == stop_at:
            break
        s += x[j]
        hits += 1
        j += 1
    if j == n:
        j = n - 1
    return s, hits, j


for stop_at in [10 ** 9, 250, 1, 499, 10 ** 9]:
    for _ in range(10):
        assert walk(x, 500, stop_at) == walk_ref(x, 500, stop_at), stop_at


# A division by zero on some trip: the exception after the trips before it.
def divide(d, n, out):
    q = 0.0
    for j in range(n):
        q += 1.0 / d[j]
        out[0] = j
    return q


d = [float(k + 1) for k in range(400)]
out = [0]
for _ in range(20):
    divide(d, 400, out)
d[250] = 0.0
for _ in range(3):
    out[0] = -1
    try:
        divide(d, 400, out)
        assert False, 'expected ZeroDivisionError'
    except ZeroDivisionError:
        assert out[0] == 249, out[0]


# Inner loops under an outer one (entered half way by the interpreter on the
# first call), their sums read by the outer loop, and an inner count of zero.
def table(n, m):
    total = 0
    rows = 0
    for i in range(n):
        row = 0
        for j in range(m if i % 5 else 0):
            row += i * j
        total += row
        rows += 1
    return total, rows


def table_ref(n, m):
    total = 0
    for i in range(n):
        if i % 5:
            total += i * (m * (m - 1) // 2)
    return total, n


for n, m in [(300, 300), (10, 3), (300, 300), (1, 0), (40, 1)]:
    assert table(n, m) == table_ref(n, m), (n, m)


# Several accumulators, swapped every trip (the value round the loop is the
# other phi's: it must be the current one, not the entry's).
def swaps(n):
    a = 1
    b = 2
    for j in range(n):
        a, b = b, a + j
    return a, b


def swaps_ref(n):
    a = 1
    b = 2
    j = 0
    while j < n:
        a, b = b, a + j
        j += 1
    return a, b


for n in [400, 3, 0, 1, 400]:
    assert swaps(n) == swaps_ref(n), n


# The same as inner loops (where a trip made two tests: the header's, and
# the one on the way back that writes the loop's variable on the last trip),
# under an outer loop, each value read after the inner loop.
def inner_sums(x, n, rounds):
    out = []
    for i in range(rounds):
        s = 0
        t = 0.0
        for j in range(n):
            s += x[j] + i
            t += x[j] * 0.5
        out.append((s, t, j))
    return out


def inner_sums_ref(x, n, rounds):
    out = []
    i = 0
    while i < rounds:
        s = 0
        t = 0.0
        j = 0
        while j < n:
            s += x[j] + i
            t += x[j] * 0.5
            j += 1
        out.append((s, t, j - 1))
        i += 1
    return out


for n in [500, 7, 1, 500]:
    assert inner_sums(x, n, 30) == inner_sums_ref(x, n, 30), n
for _ in range(3):
    assert inner_sums(y, 500, 30) == inner_sums_ref(y, 500, 30)   # the float half way



# A trip that cannot be redone: a resume half way (the division by zero)
# that handed the interpreter the entry's values would count the trips
# before it twice.
def inner_count(d, n, rounds, cnt):
    s = 0.0
    for i in range(rounds):
        s = 0.0
        for j in range(n):
            cnt[0] += 1
            s += 1.0 / d[j]
    return s


d = [float(k + 1) for k in range(500)]
for _ in range(3):
    cnt = [0]
    inner_count(d, 500, 30, cnt)
    assert cnt == [500 * 30], cnt
d[321] = 0.0
for _ in range(3):
    cnt = [0]
    try:
        inner_count(d, 500, 30, cnt)
        assert False, 'expected ZeroDivisionError'
    except ZeroDivisionError:
        assert cnt == [322], cnt


def inner_walk(x, n, stop_at, rounds):
    out = []
    for i in range(rounds):
        s = 0
        hits = 0
        for j in range(n):
            if x[j] % 3 == 0:
                continue
            if x[j] == stop_at + i:
                break
            s += x[j]
            hits += 1
        out.append((s, hits, j))
    return out


def inner_walk_ref(x, n, stop_at, rounds):
    return [walk_ref(x, n, stop_at + i) for i in range(rounds)]


for stop_at in [10 ** 9, 250, 1, 470, 10 ** 9]:
    assert inner_walk(x, 500, stop_at, 30) == inner_walk_ref(x, 500, stop_at, 30), stop_at


def inner_divide(d, n, out, rounds):
    q = 0.0
    for i in range(rounds):
        for j in range(n):
            q += 1.0 / d[j]
            out[0] = j
            out[1] = i
    return q


d = [float(k + 1) for k in range(400)]
out = [0, 0]
for _ in range(5):
    inner_divide(d, 400, out, 20)
d[250] = 0.0
for _ in range(3):
    out[0] = out[1] = -1
    try:
        inner_divide(d, 400, out, 20)
        assert False, 'expected ZeroDivisionError'
    except ZeroDivisionError:
        assert out == [249, 0], out


def inner_swaps(n, rounds):
    out = []
    for i in range(rounds):
        a = i
        b = 2
        for j in range(n):
            a, b = b, a + j
        out.append((a, b))
    return out


for n in [400, 3, 0, 1, 400]:
    want = []
    for i in range(30):
        a = i
        b = 2
        j = 0
        while j < n:
            a, b = b, a + j
            j += 1
        want.append((a, b))
    assert inner_swaps(n, 30) == want, n

print('ok')
