"""A list item that is not a number is held as its two words in registers: an instance is read through its pointer, and
the words reach the frame only where something needs them there (an exit, a call, the end of the loop)."""


class P:
    def __init__(self, v, w, tag):
        self.v = v
        self.w = w
        self.tag = tag
        self.items = [v, v + 1]
        self.peer = None


class Q:
    def __init__(self, v):
        self.v = v
        self.w = 0.5


def make(n):
    return [P(k, 0.5 * k, 't%d' % (k % 3)) for k in range(n)]


def reads(ps, n):
    s = 0
    t = 0.0
    for i in range(n):
        p = ps[i]
        s += p.v
        t += p.w
    return s, t


def writes(ps, n, d):
    for i in range(n):
        p = ps[i]
        p.v = p.v + d
        p.w = p.w * 0.5 + d
    return [(p.v, p.w) for p in ps]


def copies(ps, n):
    # a field that is not a number (copied out), and one that is a list (indexed)
    out = []
    s = 0
    for i in range(n):
        p = ps[i]
        out.append(p.tag)
        s += p.items[1]
    return s, ''.join(out)


def links(ps, n):
    # a reference stored into the item (the write barrier needs the instance)
    for i in range(n):
        p = ps[i]
        p.peer = ps[n - 1 - i]
    return [p.peer.v for p in ps]


def adopt(ps, kids, n):
    for i in range(n):
        p = ps[i]
        p.peer = kids[i]


def same_object(ps, n):
    # two names for one instance: a store through one is read through the other
    s = 0
    for i in range(n):
        a = ps[i]
        b = ps[i]
        a.v = a.v + 1
        s += b.v
        b.v = b.v - 1
        s += a.v
    return s


def another_class(xs, n):
    s = 0
    for i in range(n):
        x = xs[i]
        s += x.v
    return s


def not_an_instance(xs, n):
    s = 0
    try:
        for i in range(n):
            x = xs[i]
            s += x.v
    except AttributeError as e:
        return s, i, type(e).__name__
    return s, n, None


def another_shape(ps, n):
    s = 0
    for i in range(n):
        p = ps[i]
        s += p.v
    return s


def kept(ps, n):
    # the item is what the loop leaves behind, and what a call inside it gets
    seen = []
    last = None
    for i in range(n):
        last = ps[i]
        if i % 7 == 3:
            seen.append(tag_of(last))
    return last.v, ''.join(seen)


def tag_of(p):
    return p.tag


def tests(ps, n):
    c = 0
    for i in range(n):
        p = ps[i]
        if p is None:
            c += 100
        elif p:
            c += 1
        if p == ps[0]:
            c += 1000
    return c


def moved(ps, qs, n):
    # items stored elsewhere as they are, and returned
    for i in range(n):
        qs[n - 1 - i] = ps[i]
    return [q.v for q in qs]


def nested(rows, n, m):
    s = 0
    for i in range(n):
        row = rows[i]
        for j in range(m):
            s += row[j]
        a, b = pairs_of(rows)[i & 1]
        s += a - b
    return s


def pairs_of(rows):
    return [(1, 2), (5, 3)]


def tuples(ts, n):
    s = 0.0
    for i in range(n):
        t = ts[i]
        x, y = t
        s += x * y + t[0]
    return s


def strings(words, n):
    c = 0
    out = []
    for i in range(n):
        w = words[i]
        c += len(w)
        if w == 'bb':
            out.append(w)
    return c, out


def pair_loop(ps, n):
    e = 0.0
    for i in range(n):
        a = ps[i]
        av = a.v
        for j in range(i + 1, n):
            b = ps[j]
            d = av - b.v
            b.w = b.w + d * 0.25
            e += d * d
        a.w = a.w - e
    return e, [p.w for p in ps]


def run_reads():
    ps = make(40)
    return [reads(ps, 40) for r in range(300)][-1]


def run_writes():
    ps = make(12)
    for r in range(400):
        out = writes(ps, 12, r % 3)
    return out


def run_copies():
    ps = make(9)
    return [copies(ps, 9) for r in range(300)][-1]


def run_links():
    ps = make(10)
    for r in range(300):
        out = links(ps, 10)
    return out


def run_adopt():
    # instances that have lived through collections take references to new ones, which nothing else keeps: the
    # collector must have been told about each store
    ps = make(8)
    junk = [[k] for k in range(30000)]
    total = 0
    for r in range(400):
        kids = [P(r + k, 0.0, 'k') for k in range(8)]
        adopt(ps, kids, 8)
        kids = None
        junk = [[r, k] for k in range(1500)]
        total += sum([p.peer.v + p.peer.items[1] for p in ps])
    return total


def run_same_object():
    ps = make(6)
    return [same_object(ps, 6) for r in range(400)][-1]


def run_another_class():
    xs = make(16)
    a = sum([another_class(xs, 16) for r in range(300)])
    xs[9] = Q(1000)                 # another class where every item was a P
    b = another_class(xs, 16)
    xs[3] = Q(-7)
    return a, b, another_class(xs, 16)


def run_not_an_instance():
    xs = make(16)
    a = [not_an_instance(xs, 16) for r in range(300)][-1]
    xs[11] = None
    b = not_an_instance(xs, 16)
    xs[11] = 4
    c = not_an_instance(xs, 16)
    xs[2] = 'text'
    return a, b, c, not_an_instance(xs, 16)


def run_another_shape():
    ps = make(16)
    a = sum([another_shape(ps, 16) for r in range(300)])
    ps[5].extra = 1                 # one more attribute: another shape
    b = another_shape(ps, 16)
    del ps[7].w                     # and one less
    return a, b, another_shape(ps, 16)


def run_kept():
    ps = make(30)
    return [kept(ps, 30) for r in range(300)][-1]


def run_tests():
    ps = make(20)
    a = [tests(ps, 20) for r in range(300)][-1]
    ps[4] = None
    return a, tests(ps, 20)


def run_moved():
    ps = make(8)
    qs = [None] * 8
    for r in range(400):
        out = moved(ps, qs, 8)
    return out


def run_nested():
    rows = [[k, k + 1, None] for k in range(10)]
    for row in rows:
        row[2] = row[0] * 2
    return [nested(rows, 10, 3) for r in range(300)][-1]


def run_tuples():
    ts = [(0.5 * k, 2.0 + k) for k in range(20)]
    return [tuples(ts, 20) for r in range(300)][-1]


def run_strings():
    words = ['a', 'bb', 'ccc', 'bb', 'dddd']
    return [strings(words, 5) for r in range(400)][-1]


def run_pair_loop():
    ps = [P(float(k), 0.5 * k, 't') for k in range(6)]
    for r in range(600):
        out = pair_loop(ps, 6)
    return round(out[0], 6), [round(w, 3) for w in out[1]]


CASES = [
    ('reads', run_reads),
    ('writes', run_writes),
    ('copies', run_copies),
    ('links', run_links),
    ('adopt', run_adopt),
    ('same_object', run_same_object),
    ('another_class', run_another_class),
    ('not_an_instance', run_not_an_instance),
    ('another_shape', run_another_shape),
    ('kept', run_kept),
    ('tests', run_tests),
    ('moved', run_moved),
    ('nested', run_nested),
    ('tuples', run_tuples),
    ('strings', run_strings),
    ('pair_loop', run_pair_loop),
]

EXPECTED = {
    'reads': '(780, 390.0)',
    'writes': '[(399, 1.4285714285714286), (400, 1.4285714285714286), (401, 1.4285714285714286), (402, 1.4285714285714286), (403, 1.4285714285714286), (404, 1.4285714285714286), (405, 1.4285714285714286), (406, 1.4285714285714286), (407, 1.4285714285714286), (408, 1.4285714285714286), (409, 1.4285714285714286), (410, 1.4285714285714286)]',
    'copies': "(45, 't0t1t2t0t1t2t0t1t2')",
    'links': '[9, 8, 7, 6, 5, 4, 3, 2, 1, 0]',
    'adopt': '1302400',
    'same_object': '36',
    'another_class': '(36000, 1111, 1101)',
    'not_an_instance': "((120, 16, None), (55, 11, 'AttributeError'), (55, 11, 'AttributeError'), (1, 2, 'AttributeError'))",
    'another_shape': '(36000, 120, 120)',
    'kept': "(29, 't0t1t2t0')",
    'tests': '(1020, 1119)',
    'moved': '[7, 6, 5, 4, 3, 2, 1, 0]',
    'nested': '195',
    'tuples': '1520.0',
    'strings': "(12, ['bb', 'bb'])",
    'pair_loop': '(105.0, [-33000.0, -51149.5, -59849.0, -63298.5, -64498.0, -65247.5])',
}

for name, fn in CASES:
    got = str(fn())
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
