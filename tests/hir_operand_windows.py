"""Operand windows built where their first operand already is: a call, a display or a string whose operands were
computed around a local moves only the operands out of place, and writes the last one straight into its slot."""

G = [1.5, 2.5]
H = 7
LOG = []


def f3(a, b, c):
    return (a, b, c)


def f5(a, b, c, d, e):
    return (a, b, c, d, e)


def fk(a, b, c=0, d=0):
    return (a, b, c, d)


def fv(*args, **kw):
    return (args, sorted(kw.items()))


def note(x):
    LOG.append(x)
    return x


class Box:
    def __init__(self, v):
        self.v = v

    def take(self, a, b, c):
        return (self.v, a, b, c)

    def make(self):
        return Box(self.v + 1)


def local_between(n):
    # a global, a local, a constant: the shape of nbody's advance(bodies, n, dt)
    out = []
    for i in range(n):
        out.append(f3(G, i, 0.01))
    return out


def local_first_and_last(x, y):
    return f5(x, H, y, H + 1, x), f5(H, x, x, H, y), f5(H, H, x, y, 2)


def computed_last(x, y):
    return f3(x, y, x + y), f3(G[0], x, G[1] * y), f3(H, y, -x), f3(H, y, not x), f3(x, H, G[1])


def temp_twice(x):
    return f5(note(x), x, note(x + 1), x, note(x + 2)), f3(H + x, x, H + x)


def value_lives_on(x):
    t = note(x) * 2
    return f3(t, x, t + 1), t


def nested_calls(x, y):
    return f3(f3(H, x, 1), y, f3(x, f3(H, y, 2), 3)), f3(x, f3(y, x, H), y)


def methods(x, y):
    b = Box(x)
    return b.take(H, y, 3), b.make().take(y, x, y + 1), Box(H).take(x, G[0], y)


def keywords(x, y):
    return fk(H, x, d=4), fk(x, H, c=y, d=H), fk(H, x, d=y + 1, c=2), fv(H, x, 5, k=y, j=H)


def stars(x, a, b):
    return fv(H, *a, x, *b, 9), fv(*a, x, H, k=x), fv(H, x, **{'z': x}), [0, *a, 9, *b, 10], (H, *a, x), sorted({H, *a, x})


def displays(x, y):
    return ([H, x, 1], (G[0], y, 2.5), {H: x, y: H + 1}, [x, H, y, 3], (H, (x, H), [y, H, (H, x, 4)]),
            sorted({H, x, 5}))


def own_window(a):
    # the item computed last is built in the slot it was read from
    return [0, *a, 9], [H, a, (9,)], (H, a, [a, H, (1,)]), f3(H, a, (H,)), f3(H, a, [H, a, {H: a}])


def own_window_globals():
    # nothing but temporaries: every operand is evaluated into the next free one
    return [0, *G, 9], [H, G, (9,)], f3(H, G, (H,)), [0, *G, 9, *G, 10], f5(H, G, [H], G, (G, H, [H]))


def strings(x, y):
    return f'{H}{x}-{y + 1}', f'{x}{H}{y}', '%s/%s/%s' % (H, x, 3), f'{H:>3}{x!r}{G[0]:.2f}'


def subscripts(x, d):
    d[H, x, 1] = x
    d[x, H] = (H, x, 2)
    return sorted(d.items()), G[0:x:1], [10, 20, 30, 40][H - 6:x:1]


def conditions(x, y):
    return f3(H if x else 1, y, 2), f3(H, x or y, 3), f3(H, y, x and 4), f3(H, x, 5 if y else 6)


def comprehensions(x, n):
    return [f3(H, x, k) for k in range(n)], [f3(H, k, 2) for k in range(n)], {k: f3(k, x, H) for k in range(n)}


def errors(x):
    out = []
    try:
        f3(H, x, 1 // x)
    except ZeroDivisionError as e:
        out.append(type(e).__name__)
    try:
        f3(H, x)
    except TypeError as e:
        out.append(type(e).__name__)
    return out, f3(H, x, 2)


def order(x):
    del LOG[:]
    r = f5(note(1), x, note(2), x, note(3)), [note(4), x, note(5)], {note(6): x, x: note(7)}
    return r, list(LOG)


def many(x):
    return f5(H, x, H + 1, x, H + 2), fv(H, x, 1, x, 2, x, 3, x, 4, x, 5, x, 6, x, 7, x, 8)


def hot(n):
    total = 0.0
    for i in range(n):
        a, b, c = f3(G[0], i, 0.5)
        total += a + b * c
        total += Box(i).take(H, i, 1)[2]
    return total


CASES = [
    ('local_between', lambda: local_between(3)),
    ('local_first_and_last', lambda: local_first_and_last(3, 'y')),
    ('computed_last', lambda: computed_last(2, 5)),
    ('temp_twice', lambda: temp_twice(4)),
    ('value_lives_on', lambda: value_lives_on(6)),
    ('nested_calls', lambda: nested_calls('x', 'y')),
    ('methods', lambda: methods(1, 2)),
    ('keywords', lambda: keywords(1, 2)),
    ('stars', lambda: stars(5, [1, 2], (3,))),
    ('displays', lambda: displays(8, 9)),
    ('own_window', lambda: own_window([1, 2])),
    ('own_window_globals', own_window_globals),
    ('strings', lambda: strings(4, 5)),
    ('subscripts', lambda: subscripts(2, {})),
    ('conditions', lambda: (conditions(0, 3), conditions(2, 0))),
    ('comprehensions', lambda: comprehensions('x', 3)),
    ('errors', lambda: errors(0)),
    ('order', lambda: order('x')),
    ('many', lambda: many('x')),
    ('hot', lambda: hot(3000)),
]

EXPECTED = {
    'local_between': '[([1.5, 2.5], 0, 0.01), ([1.5, 2.5], 1, 0.01), ([1.5, 2.5], 2, 0.01)]',
    'local_first_and_last': "((3, 7, 'y', 8, 3), (7, 3, 3, 7, 'y'), (7, 7, 3, 'y', 2))",
    'computed_last': '((2, 5, 7), (1.5, 2, 12.5), (7, 5, -2), (7, 5, False), (2, 7, 2.5))',
    'temp_twice': '((4, 4, 5, 4, 6), (11, 4, 11))',
    'value_lives_on': '((12, 6, 13), 12)',
    'nested_calls': "(((7, 'x', 1), 'y', ('x', (7, 'y', 2), 3)), ('x', ('y', 'x', 7), 'y'))",
    'methods': '((1, 7, 2, 3), (2, 2, 1, 3), (7, 1, 1.5, 2))',
    'keywords': "((7, 1, 0, 4), (1, 7, 2, 7), (7, 1, 2, 3), ((7, 1, 5), [('j', 7), ('k', 2)]))",
    'stars': "(((7, 1, 2, 5, 3, 9), []), ((1, 2, 5, 7), [('k', 5)]), ((7, 5), [('z', 5)]), [0, 1, 2, 9, 3, 10], (7, 1, 2, 5), [1, 2, 5, 7])",
    'displays': '([7, 8, 1], (1.5, 9, 2.5), {7: 8, 9: 8}, [8, 7, 9, 3], (7, (8, 7), [9, 7, (7, 8, 4)]), [5, 7, 8])',
    'own_window': '([0, 1, 2, 9], [7, [1, 2], (9,)], (7, [1, 2], [[1, 2], 7, (1,)]), (7, [1, 2], (7,)), (7, [1, 2], [7, [1, 2], {7: [1, 2]}]))',
    'own_window_globals': '([0, 1.5, 2.5, 9], [7, [1.5, 2.5], (9,)], (7, [1.5, 2.5], (7,)), [0, 1.5, 2.5, 9, 1.5, 2.5, 10], (7, [1.5, 2.5], [7], [1.5, 2.5], ([1.5, 2.5], 7, [7])))',
    'strings': "('74-6', '475', '7/4/3', '  741.50')",
    'subscripts': '([((2, 7), (7, 2, 2)), ((7, 2, 1), 2)], [1.5, 2.5], [20])',
    'conditions': '(((1, 3, 2), (7, 3, 3), (7, 3, 0), (7, 0, 5)), ((7, 0, 2), (7, 2, 3), (7, 0, 4), (7, 2, 6)))',
    'comprehensions': "([(7, 'x', 0), (7, 'x', 1), (7, 'x', 2)], [(7, 0, 2), (7, 1, 2), (7, 2, 2)], {0: (0, 'x', 7), 1: (1, 'x', 7), 2: (2, 'x', 7)})",
    'errors': "(['ZeroDivisionError', 'TypeError'], (7, 0, 2))",
    'order': "(((1, 'x', 2, 'x', 3), [4, 'x', 5], {6: 'x', 'x': 7}), [1, 2, 3, 4, 5, 6, 7])",
    'many': "((7, 'x', 8, 'x', 9), ((7, 'x', 1, 'x', 2, 'x', 3, 'x', 4, 'x', 5, 'x', 6, 'x', 7, 'x', 8), []))",
    'hot': '6752250.0',
}

for name, fn in CASES:
    got = str(fn())
    assert got == EXPECTED[name], (name, got, EXPECTED[name])

# at module level every name is a global: the same windows over temporaries only
x = 3
a = [1, 2]
assert f3(H, x, 0.5) == (7, 3, 0.5)
assert f5(H, x, H + 1, x, G[0]) == (7, 3, 8, 3, 1.5)
assert [0, *a, 9, *a, 10] == [0, 1, 2, 9, 1, 2, 10]
assert [H, a, (9,)] == [7, [1, 2], (9,)]
assert Box(x).take(H, x, 1) == (3, 7, 3, 1)
assert f'{H}{x}-{x + 1}' == '73-4'
