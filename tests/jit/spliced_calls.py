"""A call of a function with loops, made in a loop, is compiled into the caller's loop (the callee's body spliced in):
results, exits inside the callee, returns, exceptions and rebinding must be those of the call."""


class Body:
    def __init__(self, x, v, m):
        self.x = x
        self.v = v
        self.m = m


def advance(bodies, n, dt):
    for i in range(n):
        a = bodies[i]
        ax = a.x
        av = a.v
        for j in range(i + 1, n):
            b = bodies[j]
            d = ax - b.x
            mag = dt / (d * d + 1.0)
            av = av - d * b.m * mag
            b.v = b.v + d * a.m * mag
        a.v = av
        a.x = ax + dt * av


def simulate(steps, k):
    bodies = [Body(float(i), 0.5 * i, 1.0 + i) for i in range(k)]
    for step in range(steps):
        advance(bodies, k, 0.01)
    return [round(b.x, 9) for b in bodies], [round(b.v, 9) for b in bodies]


def total(values, n):
    t = 0
    for i in range(n):
        t += values[i]
    return t


def sums(values, n, rounds):
    # the callee returns a value the caller accumulates
    s = 0
    for r in range(rounds):
        s += total(values, n) + r
    return s


def first_over(values, limit):
    # several returns, one from inside the loop
    for i in range(len(values)):
        if values[i] > limit:
            return i
    return -1


def scans(values, rounds):
    found = 0
    for r in range(rounds):
        found += first_over(values, r % 40)
    return found


def mixed(values, n, rounds):
    # the values change type in the middle: an exit inside the callee, with the caller's state pending
    s = 0.0
    for r in range(rounds):
        if r == rounds - 7:
            values[3] = 2.5
        s = s + total(values, n) * 0.5 + r
    return s


def weigh(items, n):
    w = 0
    for i in range(n):
        w += items[i].m
    return w


def raises(items, n, rounds):
    # an exception inside the callee leaves both through the caller
    done = 0
    try:
        for r in range(rounds):
            if r == rounds - 3:
                items[2] = None
            done += weigh(items, n)
    except AttributeError as e:
        return done, r, str(e)
    return done, -1, ''


def bump(counter, n):
    for i in range(n):
        counter[0] += 1
    return counter[0]


def rebind(rounds):
    # the function's name is given another function while the loop runs
    global bump
    counter = [0]
    seen = []
    original = bump
    for r in range(rounds):
        if r == rounds - 5:
            bump = lambda c, n: -1
        seen.append(bump(counter, 3))
    bump = original
    return seen[:3], seen[-6:], counter[0]


def no_iterations(values, rounds):
    s = 0
    for r in range(rounds):
        s += total(values, 0) + first_over([], 3)
    return s


def nested(values, n, a, b):
    out = 0
    for i in range(a):
        for j in range(b):
            out += total(values, n) - i + j
    return out


def keeps_locals(values, n, rounds):
    # the caller's locals around the call, read after it and by locals()
    x = 1
    y = 2.5
    for r in range(rounds):
        z = total(values, n)
        x = x + (z & 1)
        y = y + 0.5
    d = locals()
    return x, y, z, r, sorted(k for k in d if k in ('x', 'y', 'z', 'r', 'n'))


class Cell:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def cells_total(cells, n):
    t = 0.0
    for i in range(n):
        c = cells[i]
        t += c.x + c.y
        c.x = c.x + 1.0
    return t


def across(cells, box, rounds):
    # operands computed before the call and used after it live in temporaries across the callee
    s = 0.0
    for r in range(rounds):
        s = box.x * 2.0 + cells_total(cells, 4) - (box.y + r)
        box.x = s * 0.001
    return round(s, 6), round(box.x, 9)


def odd_instance(rounds):
    # an instance of the class that is not built as its class's instances are: list.__new__(Cell) makes one
    # here (CPython refuses: None stands in, which has no attribute x either)
    cells = [Cell(float(i), 0.5) for i in range(6)]
    acc = 0.0
    for r in range(rounds):
        acc += cells_total(cells, 6)
    try:
        cells[3] = list.__new__(Cell)
    except TypeError:
        cells[3] = None
    failed = False
    try:
        for r in range(rounds):
            acc += cells_total(cells, 6)
    except AttributeError:
        failed = True
    cells[3] = Cell(1.0, 2.0)
    for r in range(rounds):
        acc += cells_total(cells, 6)
    return acc, failed


# at module level the accumulators are globals, loaded into temporaries before the call
G_CELLS = [Cell(float(i), 0.5) for i in range(8)]
g_acc = 0.0
g_count = 0
for g_r in range(3000):
    g_acc += cells_total(G_CELLS, 8)
    g_count += 1
G_INTS = list(range(10))
g_sum = 0
for g_r in range(3000):
    g_sum = g_sum + total(G_INTS, 10) - g_r


EXPECTED = {
    'simulate': '([55.667266319, 54.523402827, 57.641950662, 56.340126459, 55.399914041], [2.276234604, 0.207617504, -1.117744857, 2.417634894, 2.198245077])',
    'sums': '8173500',
    'scans': '61500',
    'mixed': '4783498.25',
    'raises': '(44955, 2997, "\'NoneType\' object has no attribute \'m\'")',
    'rebind': '([3, 6, 9], [8985, -1, -1, -1, -1, -1], 8985)',
    'no_iterations': '-3000',
    'nested': '120000',
    'keeps_locals': "(1, 1502.5, 36, 2999, ['n', 'r', 'x', 'y', 'z'])",
    'across': '(9019.533054, 9.019533054)',
    'odd_instance': '(44065000.0, True)',
    'module_level': '(36084000.0, 3000, -4363500, 2999)',
}
VALUES = list(range(50))
RESULTS = {
    'simulate': simulate(4000, 5),
    'sums': sums(VALUES, 50, 3000),
    'scans': scans(VALUES, 3000),
    'mixed': mixed(list(range(20)), 20, 3000),
    'raises': raises([Body(1.0, 2.0, i) for i in range(6)], 6, 3000),
    'rebind': rebind(3000),
    'no_iterations': no_iterations(VALUES, 3000),
    'nested': nested(VALUES, 10, 60, 50),
    'keeps_locals': keeps_locals(VALUES, 9, 3000),
    'across': across([Cell(float(i), 0.25) for i in range(4)], Cell(1.5, 2.5), 3000),
    'odd_instance': odd_instance(2000),
    'module_level': (g_acc, g_count, g_sum, g_r),
}
for name in RESULTS:
    got = str(RESULTS[name])
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
