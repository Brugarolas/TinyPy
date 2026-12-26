"""Locals an inner range loop writes before reading them are written to the frame when the loop ends, not on every
iteration: what a later call, an exit in the middle, a break or an empty loop must still see."""


class P:
    def __init__(self, x, w):
        self.x = x
        self.w = w


def pairs(ps, n, dt):
    # the shape of nbody's advance: locals of the inner body, read by nothing after it
    for i in range(n):
        a = ps[i]
        ax = a.x
        for j in range(i + 1, n):
            b = ps[j]
            dx = ax - b.x
            d2 = dx * dx + 1.0
            mag = dt / d2
            b.w = b.w + dx * mag
        a.w = a.w - ax * dt


def run_pairs():
    ps = [P(float(k), 0.5 * k) for k in range(6)]
    for step in range(3000):
        pairs(ps, 6, 0.01)
    return [round(p.w, 9) for p in ps]


def seen_after(n, m):
    # locals() after the inner loop reads the values of its last iteration
    out = []
    for i in range(n):
        for j in range(m):
            p = i * 10 + j
            q = p * 0.5
            r = q > 3.0
        d = locals()
        out.append((d.get('j'), d.get('p'), d.get('q'), d.get('r')))
    return out[:3], out[-1], len(out)


def empty_then_full(n):
    # an inner loop that runs no iteration leaves what the frame had
    seen = []
    t = -1
    u = -1.5
    for i in range(n):
        for j in range(i % 3):
            t = i + j
            u = t * 2.5
        seen.append((t, u))
    return seen[:7], seen[-1]


def leaves_early(n, m, stop):
    # a break carries the values of its own iteration
    total = 0
    for i in range(n):
        for j in range(m):
            v = i * j
            w = v + 0.25
            if v >= stop:
                break
        total += v
        last = (j, v, w)
    return total, last


def skips(n, m):
    # `continue` before the write: the local is read before written on that path, so it is not late
    acc = 0
    k = 7
    for i in range(n):
        for j in range(m):
            if (i + j) % 3 == 0:
                continue
            k = i * j
        acc += k
    return acc, k


def type_changes(n, m):
    # the body's local changes type in the middle of the run: an exit with the value pending
    seen = []
    for i in range(n):
        for j in range(m):
            v = i * j if i < n - 3 else i * j + 0.5
            s = v + 1
        seen.append((v, s))
    return seen[0], seen[n - 4], seen[n - 3], seen[-1]


def after_error(n, m, bad):
    # an exception leaves the loop in the middle of an iteration
    values = [1.0] * m
    done = []
    try:
        for i in range(n):
            for j in range(m):
                e = values[j] + j
                f = e * 2.0 if i < n - 1 or j != bad else e + 'x'
            done.append((i, f))
    except TypeError:
        return len(done), done[-1], j, e, f
    return None


def three_deep(a, b, c):
    out = 0
    for i in range(a):
        for j in range(b):
            for k in range(c):
                x = i + j + k
                y = x * 1.5
            z = y + j
        out += int(z) + x + k
    return out, x, y, z, k


def reused_name(n, m):
    # the same local written by two inner loops and read between them
    acc = 0.0
    for i in range(n):
        for j in range(m):
            t = i + j * 0.5
        acc += t
        for j in range(m + 1):
            t = i - j * 0.25
        acc += t
    return round(acc, 6), t, j


def long_inner(n):
    # entered at the inner header by the interpreter (a long first loop), then run again
    s = 0
    for i in range(3):
        for j in range(n):
            g = j * 2
            h = g + 0.5
        s += g
    return s, g, h, j


EXPECTED = {
    'run_pairs': '[0.0, -44.5, -86.0, -124.5, -161.058823529, -196.328054299]',
    'seen_after': '([(3, 3, 1.5, False), (3, 13, 6.5, True), (3, 23, 11.5, True)], (3, 2993, 1496.5, True), 300)',
    'empty_then_full': '([(-1, -1.5), (1, 2.5), (3, 7.5), (3, 7.5), (4, 10.0), (6, 15.0), (6, 15.0)], (1999, 4997.5))',
    'leaves_early': '(10692703, (3, 5997, 5997.25))',
    'skips': '(17665350, 39556)',
    'type_changes': '((0, 1), (4356, 4357), (4367.5, 4368.5), (4389.5, 4390.5))',
    'after_error': '(1999, (1998, 12.0), 3, 4.0, 6.0)',
    'three_deep': '(128850, 315, 472.5, 483.5, 5)',
    'reused_name': '(159800.0, 398.0, 4)',
    'long_inner': '(119994, 39998, 39998.5, 19999)',
}

RESULTS = {
    'run_pairs': run_pairs(),
    'seen_after': seen_after(300, 4),
    'empty_then_full': empty_then_full(2000),
    'leaves_early': leaves_early(2000, 9, 5990),
    'skips': skips(900, 45),
    'type_changes': type_changes(400, 12),
    'after_error': after_error(2000, 6, 3),
    'three_deep': three_deep(300, 12, 6),
    'reused_name': reused_name(400, 4),
    'long_inner': long_inner(20000),
}
for name in RESULTS:
    got = str(RESULTS[name])
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
