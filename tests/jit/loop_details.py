"""Small things compiled loops do: a comparison that selects a value without making a bool first, a constant power
computed where its base is, and what was read from an object before an inner loop still used after it."""


class P:
    def __init__(self, v, w):
        self.v = v
        self.w = w


def triangle(n):
    # range(i + 1, n): the length is max(0, n - i - 1), a comparison choosing between a difference and zero
    s = 0
    for i in range(n + 3):
        for j in range(i + 1, n):
            s += j - i
        for j in range(n - i, 2):
            s -= j
    return s


def spans(pairs):
    # range(a, b) by ones, from starts and to stops on both sides of what the compiled loop takes (2**30)
    t = 0
    for a, b in pairs:
        n = 0
        for j in range(a, b):
            t += (j * j + j) % 1009     # a product that only fits while j is as small as the loop was promised
            n += 1
            if n > 40:
                break
        t += n * 7
    return t


def spans_from_constants(stops):
    t = 0
    for b in stops:
        n = 0
        for j in range(5, b):
            t += (j * j - j) % 251
            n += 1
            if n > 40:
                break
        for j in range(-3, b):
            t += (j * j - j) % 251
            n += 1
            if n > 80:
                break
        for j in range(1073741820, b):
            t += (j * j - j) % 251
            n += 1
            if n > 120:
                break
        t += n
    return t


def picks(xs, lo, hi):
    a = b = c = d = e = f = 0
    for x in xs:
        a += x if x > lo else lo
        b += lo if x < lo else x
        c += hi if x >= hi else x
        d += x if x <= hi else hi
        e += 1 if x == lo else 0
        f += x if x != hi else -x
        a = a if a < 1000000 else a - 1000000
    return a, b, c, d, e, f


def picks_mixed(xs, k):
    # the arms: constants, the compared values themselves, the result's own register
    t = 0
    u = 7
    for x in xs:
        t = t if t > x else x
        u = x if 3 > x else u
        t += 5 if k > 2 else 9
        u = u if x < u else u - 1
    return t, u


def powers(xs):
    out = []
    for x in xs:
        y = x
        y = y ** 0.5
        z = x
        z = z ** 2
        a = x ** -0.5
        b = x ** 1.5
        c = x ** -1.5
        d = x ** -2
        e = x ** 3
        f = x ** -1
        x = x ** 0.5
        out.append(round(y + z + a + b + c + d + e + f + x, 9))
    return out


def powers_out_of_range(xs):
    out = []
    for x in xs:
        try:
            r = x ** 0.5
        except Exception as e:
            r = type(e).__name__
        out.append(str(r))
    return out


def around(ps, n):
    # a.v is read before the inner loop, written through other names inside it, read again after it
    t = 0
    for i in range(n):
        a = ps[i]
        before = a.v
        for j in range(n):
            b = ps[j]
            b.v = b.v + 1
        t += a.v - before
        a.w = a.w + t
    return t, [p.v for p in ps], [p.w for p in ps]


def around_other_field(ps, n):
    # the inner loop writes another field: what was known of a stays known
    t = 0.0
    for i in range(n):
        a = ps[i]
        av = a.v
        for j in range(i + 1, n):
            b = ps[j]
            b.w = b.w + av
        t += a.v + a.w
    return t


def around_list(xs, n):
    # an item read before a loop that stores items, and read again after it
    t = 0
    for i in range(n):
        before = xs[i]
        for j in range(n):
            xs[j] = xs[j] + 1
        t += xs[i] - before
    return t, xs


def kept_item(ps, n):
    # the inner loop's item is read after the loop, by the outer one
    t = 0
    b = ps[0]
    for i in range(n):
        for j in range(i, n):
            b = ps[j]
            t += b.v
        t += b.v * 100
    return t, b.v


def leaves_with_item(ps, n, stop):
    # ... and by whatever follows an early way out
    t = 0
    for i in range(n):
        for j in range(n):
            b = ps[j]
            if b.v == stop:
                return t, b.v, i, j
            t += b.v
    return t, -1, n, n


def run_spans():
    B = 2 ** 30
    near = [(B - 5, B - 1), (B - 5, B), (B - 5, B + 3), (B, B + 4), (-B, -B + 4), (-B - 2, -B + 3), (-B - 6, -B - 1),
            (-3, 5), (B - 1, B - 1), (7, 3), (-B + 1, B - 1), (-B - 1, B + 1), (2 ** 40, 2 ** 40 + 3), (-2 ** 40, 4),
            (-2 ** 40, -2 ** 40 + 5), (-2 ** 33 - 2, -2 ** 33 + 2), (2 ** 33 - 2, 2 ** 33 + 2)]
    small = [(k, k + 9) for k in range(30)]
    out = []
    for r in range(20):
        out.append(spans(small))
    out.append(spans(near))
    out.append(spans(small + near))
    return out[-3:]


def run_spans_from_constants():
    B = 2 ** 30
    out = [spans_from_constants([8, 20, 3]) for r in range(30)]
    out.append(spans_from_constants([B - 2, B - 1, B, B + 1, B + 7, 2 ** 31, 2 ** 40, -5, 6, 1073741825]))
    return out[-2:]


def run_picks():
    xs = [k * 7 % 23 - 5 for k in range(400)]
    return picks(xs, 3, 11), picks(xs, -2, 0)


def run_picks_mixed():
    xs = [k * 5 % 17 for k in range(300)]
    return picks_mixed(xs, 1), picks_mixed(xs, 4)


def run_powers():
    return powers([0.25 + 0.5 * k for k in range(200)])[-3:]


def run_powers_out_of_range():
    return powers_out_of_range([4.0] * 300 + [0.0, 1e-320, 1e308, float('inf')])[-5:]


def run_around():
    ps = [P(k, 0) for k in range(7)]
    return [around(ps, 7) for r in range(200)][-1]


def run_around_other_field():
    ps = [P(k, 0.5 * k) for k in range(7)]
    return [around_other_field(ps, 7) for r in range(200)][-1]


def run_around_list():
    xs = [None] + [k for k in range(8)]
    xs = xs[1:]
    return [around_list(xs, 8) for r in range(200)][-1]


def run_kept_item():
    ps = [P(k, 0) for k in range(9)]
    return [kept_item(ps, 9) for r in range(300)][-1]


def run_leaves_with_item():
    ps = [P(k, 0) for k in range(9)]
    out = [leaves_with_item(ps, 9, 100) for r in range(200)][-1]
    return out, leaves_with_item(ps, 9, 6), leaves_with_item(ps, 9, 0)


CASES = [
    ('triangle', lambda: [triangle(n) for n in (0, 1, 2, 9, 40)]),
    ('spans', run_spans),
    ('spans_from_constants', run_spans_from_constants),
    ('picks', run_picks),
    ('picks_mixed', run_picks_mixed),
    ('powers', run_powers),
    ('powers_out_of_range', run_powers_out_of_range),
    ('around', run_around),
    ('around_other_field', run_around_other_field),
    ('around_list', run_around_list),
    ('kept_item', run_kept_item),
    ('leaves_with_item', run_leaves_with_item),
]

EXPECTED = {
    'triangle': '[1, 0, 1, 120, 10660]',
    'spans': '[100131, 94061, 194192]',
    'spans_from_constants': '[3358, 76847]',
    'picks': '((3021, 3021, 2027, 2027, 17, 2018), (2497, 2497, -262, -262, 18, 2392))',
    'picks_mixed': '((2700, -3), (1500, -3))',
    'powers': '[973719.654577409, 988527.6981696, 1003485.135458644]',
    'powers_out_of_range': "['2.0', '0.0', '9.99994433575849e-161', '1e+154', 'inf']",
    'around': '(7, [1400, 1401, 1402, 1403, 1404, 1405, 1406], [200, 400, 600, 800, 1000, 1200, 1400])',
    'around_other_field': '7031.5',
    'around_list': '(8, [1600, 1601, 1602, 1603, 1604, 1605, 1606, 1607])',
    'kept_item': '(7440, 8)',
    'leaves_with_item': '((324, -1, 9, 9), (15, 6, 0, 6), (0, 0, 0, 0))',
}

for name, fn in CASES:
    got = str(fn())
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
