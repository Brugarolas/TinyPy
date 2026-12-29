"""The indexes of x[j + c] in a range loop, checked once on the way into the
loop (ITEM_BOUNDS, jit_opt_loop_bounds): the first and the last index the
loop forms, against the list's length; the trips then index without a check.
A check that fails leaves to the interpreter, which takes the loop from its
header: the IndexError comes on the trip that makes it, after what the
trips before it did (out[] below), and the code is compiled again with a
check on every trip. So each case runs in a function of its own (exec makes
new code), hot with indexes in range first, then once with the case."""

SRC = '''
def forward(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, step):
        s += x[j + c]
        t += 1
        out[0] = s
        out[1] = t


def minus(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, step):
        s += x[j - c]
        t += 1
        out[0] = s
        out[1] = t


def constant(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, step):
        s += x[j + 3] - x[j - 2]
        t += 1
        out[0] = s
        out[1] = t


def shrinks(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, step):
        s += x[j]
        t += 1
        out[0] = s
        out[1] = t
        if j == c:
            x.pop()


def rebinds(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, step):
        s += x[j]
        t += 1
        out[0] = s
        out[1] = t
        if j == c:
            x = x[:c + 2]


def up(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop):
        s += x[j + c]
        t += 1
        out[0] = s
        out[1] = t


def down(out, x, start, stop, step, c):
    s = 0
    t = 0
    for j in range(start, stop, -1):
        s += x[j + c]
        t += 1
        out[0] = s
        out[1] = t


def nested(out, rows, start, stop, step, c):
    s = 0
    t = 0
    for r in rows:
        for j in range(start, stop):
            s += r[j + c]
            t += 1
        out[0] = s
        out[1] = t
'''

# The same loops as while loops (no range loop, so no entry check): what each
# case must give.
REF = '''
def forward(out, x, start, stop, step, c):
    s = 0
    t = 0
    j = start
    while j < stop if step > 0 else j > stop:
        s += x[j + c]
        t += 1
        out[0] = s
        out[1] = t
        j += step


def minus(out, x, start, stop, step, c):
    s = 0
    t = 0
    j = start
    while j < stop if step > 0 else j > stop:
        s += x[j - c]
        t += 1
        out[0] = s
        out[1] = t
        j += step


def constant(out, x, start, stop, step, c):
    s = 0
    t = 0
    j = start
    while j < stop if step > 0 else j > stop:
        s += x[j + 3] - x[j - 2]
        t += 1
        out[0] = s
        out[1] = t
        j += step


def shrinks(out, x, start, stop, step, c):
    s = 0
    t = 0
    j = start
    while j < stop if step > 0 else j > stop:
        s += x[j]
        t += 1
        out[0] = s
        out[1] = t
        if j == c:
            x.pop()
        j += step


def rebinds(out, x, start, stop, step, c):
    s = 0
    t = 0
    j = start
    while j < stop if step > 0 else j > stop:
        s += x[j]
        t += 1
        out[0] = s
        out[1] = t
        if j == c:
            x = x[:c + 2]
        j += step


def up(out, x, start, stop, step, c):
    forward(out, x, start, stop, 1, c)


def down(out, x, start, stop, step, c):
    forward(out, x, start, stop, -1, c)


def nested(out, rows, start, stop, step, c):
    s = 0
    t = 0
    for r in rows:
        j = start
        while j < stop:
            s += r[j + c]
            t += 1
            j += 1
        out[0] = s
        out[1] = t
'''

ref = {}
exec(REF, ref)


def outcome(f, x, start, stop, step, c):
    out = [0, 0]
    try:
        f(out, x, start, stop, step, c)
    except IndexError:
        return 'IndexError', out
    return 'done', out


def fresh(name):
    ns = {}
    exec(SRC, ns)
    return ns[name]


N = 100
x = list(range(1, N + 1))
rows = [x] * 30


def case(name, warm, args, make=None, hot=None):
    """A new `name`, hot with `warm` (on hot(), else x), then `args` (on
    make(), else x); both against the while loop."""
    f = fresh(name)
    for _ in range(60):
        data = hot() if hot else x
        assert outcome(f, data, *warm) == outcome(ref[name], hot() if hot else x, *warm), (name, warm)
    got = outcome(f, make() if make else x, *args)
    want = outcome(ref[name], make() if make else x, *args)
    assert got == want, (name, args, got, want)
    # and once more: the code compiled again (or not) gives the same
    assert outcome(f, make() if make else x, *args) == want, (name, args)
    return got


# Past the end on the last trip: the IndexError after N trips.
assert case('forward', (0, N, 1, 0), (0, N + 1, 1, 0)) == ('IndexError', [N * (N + 1) // 2, N])
# Hot loops that count down, or start below zero, so that the region takes
# such ranges (it would leave at once for one it never saw: RANGE_BOUND).
DOWN = (N - 1, -1, -1, 0)
BELOW = (-N, 0, 1, N)
# The first index out, the last in range (a step down from the length): no trip.
assert case('forward', DOWN, (N, -1, -1, 0)) == ('IndexError', [0, 0])
assert case('forward', DOWN, (N, 0, -2, 0)) == ('IndexError', [0, 0])
# Empty ranges index nothing, whatever the list.
assert case('forward', (0, N, 1, 0), (5, 5, 1, 0)) == ('done', [0, 0])
assert case('forward', (0, N, 1, 0), (2 * N, 0, 1, 0)) == ('done', [0, 0])
assert case('forward', DOWN, (0, 2 * N, -1, 0)) == ('done', [0, 0])
assert case('forward', (0, N, 1, 0), (0, 0, 1, 0), lambda: []) == ('done', [0, 0])
# Negative indexes count from the end: valid ones, ones past the start, and
# ranges that cross zero.
assert case('forward', BELOW, (-N, 0, 1, 0)) == ('done', [N * (N + 1) // 2, N])
assert case('forward', BELOW, (-N - 1, 0, 1, 0)) == ('IndexError', [0, 0])
assert case('forward', BELOW, (-3, 3, 1, 0))[0] == 'done'
assert case('forward', BELOW, (-N, N, 1, 0))[0] == 'done'
assert case('forward', BELOW, (-N, N + 1, 1, 0))[0] == 'IndexError'
assert case('forward', DOWN, (5, -N - 2, -1, 0))[0] == 'IndexError'
assert case('forward', DOWN, (3, -3, -1, 0))[0] == 'done'
# Steps down, the last index in range or past the start.
assert case('forward', (0, N, 1, 0), (N - 1, -1, -1, 0)) == ('done', [N * (N + 1) // 2, N])
assert case('forward', DOWN, (N - 1, -N - 1, -1, 0))[0] == 'done'
assert case('forward', DOWN, (N - 1, -N - 2, -1, 0))[0] == 'IndexError'
assert case('forward', DOWN, (N - 1, -1, -3, 0))[0] == 'done'
assert case('forward', DOWN, (N + 1, 0, -3, 0)) == ('IndexError', [0, 0])
assert case('forward', DOWN, (N - 1, -N - 3, -3, 0))[0] == 'IndexError'
# Larger steps: the last index is not the stop's.
assert case('forward', (0, N, 1, 0), (1, N, 3, 0))[0] == 'done'            # 1, 4, ..., 97
assert case('forward', (0, N, 1, 0), (1, N + 1, 3, 0))[0] == 'IndexError'  # ..., 97, 100
assert case('forward', (0, N, 1, 0), (0, 2 * N, 2, 0)) == ('IndexError', [sum(x[::2]), N // 2])
assert case('forward', (0, N, 1, 0), (0, 10 ** 6, 10 ** 5, 0)) == ('IndexError', [1, 1])
assert case('forward', (0, N, 1, 0), (0, 2 ** 62, 2 ** 61, 0)) == ('IndexError', [1, 1])
# Ranges near the ends of int64, and a count above INT64_MAX.
assert case('forward', (0, N, 1, 0), (2 ** 63 - 5, 2 ** 63 - 1, 1, 0)) == ('IndexError', [0, 0])
assert case('forward', (0, N, 1, 0), (-2 ** 63, 2 ** 63 - 1, 1, 0)) == ('IndexError', [0, 0])
assert case('forward', (0, N, 1, 0), (-2 ** 63, -2 ** 63 + 3, 1, 2 ** 63 - 1)) == ('done', [x[-1] + x[0] + x[1], 3])
# The added int: j + c and j - c past either end, and sums beyond int64.
assert case('forward', (0, N - 1, 1, 1), (0, N, 1, 1)) == ('IndexError', [sum(x[1:]), N - 1])
assert case('forward', BELOW, (0, N, 1, -1))[0] == 'done'          # x[-1] first
assert case('forward', (1, N, 1, -1), (0, N, 1, -N - 1))[0] == 'IndexError'
assert case('forward', (0, N, 1, 0), (0, 5, 1, 2 ** 63 - 2)) == ('IndexError', [0, 0])
assert case('forward', (0, N, 1, 0), (2, 5, 1, 2 ** 63 - 2)) == ('IndexError', [0, 0])
assert case('minus', (1, N + 1, 1, 1), (0, N, 1, 1))[0] == 'done'           # x[-1] first
assert case('minus', (-N + 1, 1, 1, -N + 1), (-N + 1, 2, 1, -N + 1))[0] == 'IndexError'
# j - c all negative (valid, from the end) where j + c would be in range
# (and both are while hot).
assert case('minus', (10, N - 10, 1, 10), (0, 10, 1, 10)) == ('done', [sum(x[-10:]), 10])
assert case('minus', (1, N + 1, 1, 1), (2, N + 2, 1, 1)) == ('IndexError', [sum(x[1:]), N - 1])
assert case('minus', (1, N + 1, 1, 1), (0, 3, 1, -2 ** 63 + 1)) == ('IndexError', [0, 0])
# Constants on both sides of j.
assert case('constant', (2, N - 3, 1, 0), (2, N - 2, 1, 0))[0] == 'IndexError'
assert case('constant', (2, N - 3, 1, 0), (1, N - 3, 1, 0))[0] == 'done'    # x[-1] on the first trip
assert case('constant', (2, N - 3, 1, 0), (-N + 1, 0, 1, 0))[0] == 'IndexError'
# A literal step of 1 or -1 has a check of its own (JIT_ITEM_BOUNDS_UP,
# _DOWN): the first index out, the last, a negative one, empty ranges.
assert case('up', (0, N, 1, 0), (N, N + 3, 1, 0)) == ('IndexError', [0, 0])
assert case('up', (0, N, 1, 0), (0, N + 1, 1, 0)) == ('IndexError', [N * (N + 1) // 2, N])
assert case('up', (0, N, 1, 0), (0, N, 1, 1)) == ('IndexError', [sum(x[1:]), N - 1])
assert case('up', (0, N, 1, 0), (N - 1, N, 1, 0)) == ('done', [N, 1])
assert case('up', (0, N, 1, 0), (5, 5, 1, 0)) == ('done', [0, 0])
assert case('up', (0, N, 1, 0), (N + 5, N + 5, 1, 0)) == ('done', [0, 0])
assert case('up', BELOW, (-1, 2, 1, 0)) == ('done', [x[-1] + x[0] + x[1], 3])
assert case('up', BELOW, (-N - 1, 0, 1, 0)) == ('IndexError', [0, 0])
assert case('down', DOWN, (N, -1, -1, 0)) == ('IndexError', [0, 0])
assert case('down', DOWN, (N - 1, -2, -1, 0)) == ('done', [N * (N + 1) // 2 + x[-1], N + 1])
assert case('down', DOWN, (N - 1, -N - 2, -1, 0))[0] == 'IndexError'
assert case('down', DOWN, (2, -1, -1, 0)) == ('done', [x[2] + x[1] + x[0], 3])
assert case('down', DOWN, (N - 1, N - 1, -1, 0)) == ('done', [0, 0])
assert case('down', DOWN, (N + 3, N + 3, -1, 0)) == ('done', [0, 0])
assert case('down', DOWN, (N - 1, -1, -1, 1)) == ('IndexError', [0, 0])

# The list shorter on the way in than the hot calls had it (built as x was,
# so that its storage is the same: the entry check is what fails).
assert case('forward', (0, N, 1, 0), (0, N, 1, 0), lambda: list(range(1, N // 2 + 1))) == ('IndexError', [sum(x[:N // 2]), N // 2])
# The list shrinks, or is replaced, inside the loop: its length is read again.
assert case('shrinks', (0, N - 5, 1, 3), (0, N, 1, 3), lambda: list(x), lambda: list(x)) == ('IndexError', [sum(x[:N - 1]), N - 1])
assert case('shrinks', (0, N - 5, 1, 3), (0, N - 1, 1, 3), lambda: list(x), lambda: list(x))[0] == 'done'
assert case('rebinds', (0, N, 1, N), (0, N, 1, 10)) == ('IndexError', [sum(x[:12]), 12])
# An inner loop over range(start, stop), entered half way through by the
# interpreter (the first call makes the region while it runs), then a row
# too short on the way in (out[] has the rows before it: nothing in the inner
# loop writes to a list, or LICM would leave the rows' lengths in it).
short = [x] * 5 + [list(range(1, N))] + [x] * 5
assert case('nested', (0, N, 1, 0), (0, N, 1, 0), lambda: short, lambda: rows) == ('IndexError', [5 * sum(x), 5 * N])
assert case('nested', (0, N, 1, 0), (0, N - 1, 1, 1), lambda: rows, lambda: rows) == ('done', [30 * sum(x[1:]), 30 * (N - 1)])
assert case('nested', (0, N, 1, 0), (0, N, 1, 1), lambda: rows, lambda: rows) == ('IndexError', [0, 0])


# The shape of spectral-norm's Av: an inner range loop under an outer one, in
# module code (an exec'd function has no module globals, so its inner
# range() is not the region's own). One function per case, as above.
def av_a(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def av_b(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def av_c(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def av_ref(out, x, start, stop, c):
    s = 0
    t = 0
    i = 1
    while i < 30:
        j = start
        while j < stop:
            s += x[j + c] * i
            t += 1
            j += 1
        out[0] = s
        out[1] = t
        i += 1


def av_outcome(f, x, start, stop, c):
    out = [0, 0]
    try:
        f(out, x, start, stop, c)
    except IndexError:
        return 'IndexError', out
    return 'done', out


def av_case(f, data, args):
    for _ in range(40):
        assert av_outcome(f, x, 0, N, 0) == av_outcome(av_ref, x, 0, N, 0)
    got = av_outcome(f, data, *args)
    assert got == av_outcome(av_ref, data, *args), (args, got)
    assert av_outcome(f, data, *args) == got
    return got


assert av_case(av_a, list(range(1, N)), (0, N, 0)) == ('IndexError', [0, 0])
assert av_case(av_b, x, (0, N, 1)) == ('IndexError', [0, 0])
assert av_case(av_c, x, (0, N - 1, 1)) == ('done', [sum(x[1:]) * 435, 29 * (N - 1)])

# Literal steps of 1 and -1 in an inner loop (as Av's): the cheaper checks
# (JIT_ITEM_BOUNDS_UP / _DOWN). One function per case.
def up_a(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def up_b(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def up_c(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def down_a(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop, -1):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def down_b(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop, -1):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def down_c(out, x, start, stop, c):
    s = 0
    t = 0
    for i in range(1, 30):
        for j in range(start, stop, -1):
            s += x[j + c] * i
            t += 1
        out[0] = s
        out[1] = t


def step_ref(out, x, start, stop, c, step):
    s = 0
    t = 0
    i = 1
    while i < 30:
        j = start
        while j < stop if step > 0 else j > stop:
            s += x[j + c] * i
            t += 1
            j += step
        out[0] = s
        out[1] = t
        i += 1


def step_case(f, step, warm, args):
    for _ in range(40):
        assert av_outcome(f, x, *warm) == av_outcome(lambda o, d, a, b, c: step_ref(o, d, a, b, c, step), x, *warm)
    got = av_outcome(f, x, *args)
    want = av_outcome(lambda o, d, a, b, c: step_ref(o, d, a, b, c, step), x, *args)
    assert got == want, (f.__name__, args, got, want)
    return got


assert step_case(up_a, 1, (0, N, 0), (N + 2, N + 5, 0)) == ('IndexError', [0, 0])       # first out
assert step_case(up_b, 1, (0, N, 0), (-1, 2, 0)) == ('done', [(x[-1] + x[0] + x[1]) * 435, 87])  # from the end
assert step_case(up_c, 1, (0, N, 0), (N + 4, N + 4, 0)) == ('done', [0, 0])           # empty
assert step_case(down_a, -1, (N - 1, -1, 0), (N, -1, 0)) == ('IndexError', [0, 0])     # first out
assert step_case(down_b, -1, (N - 1, -1, 0), (N - 1, -2, 0)) == ('done', [(sum(x) + x[-1]) * 435, 29 * (N + 1)])
assert step_case(down_c, -1, (N - 1, -1, 0), (3, -1, 1)) == ('done', [(x[4] + x[3] + x[2] + x[1]) * 435, 29 * 4])

# Hot after a failure: the code compiled again checks every trip.
f = fresh('forward')
for _ in range(60):
    outcome(f, x, 0, N, 1, 0)
for k in range(200):
    stop = N + 1 if k % 7 == 3 else N
    assert outcome(f, x, 0, stop, 1, 0) == outcome(ref['forward'], x, 0, stop, 1, 0), k

print('ok')
