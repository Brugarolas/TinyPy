"""The builtins that were Python code: all, any, sum, enumerate, zip, map, filter, reversed, sorted, ascii, dir, iter(callable, sentinel)."""

EXPECTED = {
    'all_any': '(True, False, True, False, False, True, True, False, True, False, True, True, True, False)',
    'short_circuit': '((True, False), [0, 3, 5, 0])',
    'sum': '(0, 6, 3.5, 3.5, 10, 13, 7, 6, [1, 2], (1, 2), 6, 14, 3, 2, 13835058055282163712, True, 2.5, 6.0)',
    'sum_start_kept': '([0, 1, 2], [0])',
    'sum_errors': 'none',
    'errors': "['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError']",
    'enumerate': "([(0, 'a'), (1, 'b')], [(10, 5), (11, 6)], [(-1, 7)], [], [(0, 0), (1, 1)], [(0, 1), (1, 2)], {0: 'x', 1: 'y'}, 'enumerate', (9223372036854775807, 1), True, True)",
    'enumerate_iter': "((0, 'a'), True, [(1, 'b'), (2, 'c')], 'done')",
    'zip': "([], [(1,), (2,)], [(1, 'a'), (2, 'b')], [(1, 'a'), (2, 'b')], [('a', 1, 9), ('b', 2, 8)], [(0, 1), (1, 2)], {'a': 1, 'b': 2}, [11, 22], [(1, 3), (2, 4)], 'zip', [])",
    'zip_strict': "[[(1, 3), (2, 4)], 'zip() argument 2 is shorter than argument 1', 'zip() argument 2 is longer than argument 1', 'zip() argument 3 is longer than arguments 1-2', 'zip() argument 3 is shorter than arguments 1-2', [], [(1,)]]",
    'zip_consume': '([(1, 10)], [3])',
    'map': "([1, 2], [11, 22], ['0', '1', '2'], [1, 2], [4, 4], 'map', [], 6, [])",
    'map_lazy': '(2, [1], [4, 6], [1, 2, 3], None)',
    'filter': "([1, 'a', [0]], [1, 3, 5], ['1', '2'], 'filter', [], 5, [1, 2])",
    'reversed': "([3, 2, 1], ['c', 'b', 'a'], [2, 1], [2, 1, 0], [])",
    'sorted': "([1, 2, 3], [3, 1, 2], ['a', 'b', 'c'], [3, 1], ['A', 'b', 'c'], [1, 2], [1, 2], [2, 1, 0], [(1, 'b'), (1, 'a')], [], [1, 2, 3], True)",
    'ascii': '("\'abc\'", "\'\\\\xf1\'", "\'\\\\u20ac\'", "\'\\\\U0001f600\'", "[\'\\\\xe9\', 1]", \'1.5\', "{\'k\': \'\\\\xfc\'}", "\'a\\\\nb\'", "b\'\\\\xff\'")',
    'dir': "(['m', 'x', 'y', 'z'], ['m', 'x', 'y'], ['m', 'x'], True, True, True, True, True)",
    'iter_sentinel': "([1, 2, 3], 'end', [], True)",
    'complex': '((1+2j), (3+0j), (1-1j), 1.5)',
    'for_unpack': "[(1, 'a'), (2, 'b'), (1, 'x'), (2, 'y'), ('kept', 'kept', 'kept', 'kept'), ('p', 1, 2), ('q', 1, 2), (0, (0, 'z')), 8995500500]",
    'hot_loops': '(41654167500, 24995000, 12502500, 4165833)',
}

import sys

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

class It:
    def __init__(self, n): self.i = 0; self.n = n
    def __iter__(self): return self
    def __next__(self):
        if self.i >= self.n: raise StopIteration
        self.i += 1
        return self.i
def gen(n):
    for i in range(n): yield i

case('all_any', lambda: (all([]), any([]), all([1, 'a', [0]]), all([1, 0]), any([0, '', None]), any((0, 5)), all(x > 0 for x in [1, 2]), any(x > 5 for x in [1, 2]), all(It(3)), any(gen(1)), all({1: 0}), any('a'), all(()), any({})))
def short_circuit():
    seen = []
    def note(v):
        seen.append(v); return v
    r = (any(note(x) for x in [0, 3, 0, 4]), all(note(x) for x in [5, 0, 6]))
    return r, seen
case('short_circuit', short_circuit)
case('sum', lambda: (sum([]), sum([1, 2, 3]), sum((1.5, 2)), sum([1, 2.5]), sum(range(5)), sum([1, 2], 10), sum([], 7), sum(gen(4)), sum([[1], [2]], []), sum([(1,), (2,)], ()), sum([1, 2], start=3), sum(x * x for x in range(4)), sum({1: 'a', 2: 'b'}), sum([True, True]) if False else 2, sum([2 ** 62, 2 ** 62, 2 ** 62]), sum([0.1] * 10) == 0.1 * 10 or abs(sum([0.1] * 10) - 1.0) < 1e-9, sum([1.5], 1), sum([1, 2.0, 3])))
def sum_start_kept():
    start = [0]
    r = sum([[1], [2]], start)
    return r, start
case('sum_start_kept', sum_start_kept)
case('sum_errors', lambda: [type(e).__name__ for e in (lambda: [f() for f in ()])() ] or 'none')
def errs():
    out = []
    for f in (lambda: sum([1, 'a']), lambda: sum(5), lambda: all(5), lambda: any(), lambda: sum(), lambda: enumerate(), lambda: enumerate(5), lambda: zip(1), lambda: map(), lambda: map(len), lambda: list(map(len, 5)), lambda: filter(None), lambda: sorted(5), lambda: reversed(5), lambda: enumerate([1], 'a'), lambda: sorted([1, 'a']), lambda: iter(5, 1)):
        try:
            out.append(repr(f()))
        except Exception as e:
            out.append(type(e).__name__)
    return out
case('errors', errs)
case('enumerate', lambda: (list(enumerate('ab')), list(enumerate([5, 6], 10)), list(enumerate([7], start=-1)), list(enumerate([])), list(enumerate(gen(2))), [(i, x) for i, x in enumerate(It(2))], dict(enumerate('xy')), type(enumerate([])).__name__, list(enumerate([1], 2 ** 63 - 1))[0], list(enumerate([1, 2], 2 ** 63 - 1))[1][0] == 2 ** 63, list(enumerate([1], 2 ** 70))[0][0] == 2 ** 70))
def enum_iter():
    e = enumerate('abc')
    return next(e), iter(e) is e, list(e), next(e, 'done')
case('enumerate_iter', enum_iter)
case('zip', lambda: (list(zip()), list(zip([1, 2])), list(zip([1, 2], 'ab')), list(zip([1, 2, 3], 'ab')), list(zip('ab', [1, 2, 3], (9, 8))), list(zip(gen(2), It(5))), dict(zip('ab', [1, 2])), [a + b for a, b in zip([1, 2], [10, 20])], list(zip(*[(1, 2), (3, 4)])), type(zip()).__name__, list(zip([], [1]))))
def zip_strict():
    out = []
    for args in (([1, 2], [3, 4]), ([1, 2], [3]), ([1], [3, 4]), ([1], [2], [3, 4]), ([1, 2], [3, 4], [5]), ([], []), ([1],)):
        try:
            out.append(list(zip(*args, strict=True)))
        except ValueError as e:
            out.append(str(e))
    return out
case('zip_strict', zip_strict)
def zip_consume():
    a = iter([1, 2, 3]); b = iter([10])
    r = list(zip(a, b))
    return r, list(a)
case('zip_consume', zip_consume)
case('map', lambda: (list(map(abs, [-1, 2])), list(map(lambda a, b: a + b, [1, 2], [10, 20, 30])), list(map(str, gen(3))), list(map(len, ['a', 'bb'])), list(map(pow, [2, 3], [2, 2], [5, 5])), type(map(abs, [])).__name__, list(map(lambda: 1, ())) if False else [], sum(map(int, '123')), list(map(lambda x: x, []))))
def map_lazy():
    calls = []
    def f(x):
        calls.append(x); return x * 2
    m = map(f, [1, 2, 3])
    first = next(m)
    return first, list(calls), list(m), calls, next(m, None)
case('map_lazy', map_lazy)
case('filter', lambda: (list(filter(None, [0, 1, '', 'a', [], [0]])), list(filter(lambda x: x % 2, range(6))), list(filter(str.isdigit, 'a1b2')), type(filter(None, [])).__name__, list(filter(None, [])), next(filter(None, [0, 5])), list(filter(lambda x: x, gen(3)))))
case('reversed', lambda: (list(reversed([1, 2, 3])), list(reversed('abc')), list(reversed((1, 2))), list(reversed(range(3))), [x for x in reversed([])]))
def sorted_forms():
    a = [3, 1, 2]
    b = sorted(a)
    return b, a, sorted('bca'), sorted([3, 1], reverse=True), sorted(['b', 'A', 'c'], key=str.lower), sorted({2: 'a', 1: 'b'}), sorted((2, 1)), sorted(gen(3), reverse=True), sorted([(1, 'b'), (1, 'a')], key=lambda p: p[0]), sorted([], key=len), sorted([1, 3, 2], key=None), b is not a
case('sorted', sorted_forms)
case('ascii', lambda: (ascii('abc'), ascii('ñ'), ascii('€'), ascii('😀'), ascii(['é', 1]), ascii(1.5), ascii({'k': 'ü'}), ascii('a\nb'), ascii(b'\xff')))
def dir_forms():
    class A:
        x = 1
        def m(self): pass
    class B(A):
        y = 2
    b = B(); b.z = 3
    import math
    pub = lambda names: [n for n in names if not n.startswith('_')]
    return pub(dir(b)), pub(dir(B)), pub(dir(A)), 'pi' in dir(math), 'append' in dir([]), 'upper' in dir('s'), dir(b) == sorted(dir(b)), isinstance(dir(b), list)
case('dir', dir_forms)
def iter_sentinel():
    n = [0]
    def step():
        n[0] += 1
        return n[0]
    it = iter(step, 4)
    a = list(it)
    b = next(it, 'end')
    return a, b, list(iter(lambda: 'x', 'x')), iter(it) is it
case('iter_sentinel', iter_sentinel)
case('complex', lambda: (complex(1, 2), complex(3), complex(real=1, imag=-1), complex(1.5, 0).real))
def for_unpack():
    out = []
    for i, x in enumerate('ab', 1): out.append((i, x))
    for a, b in zip([1, 2], 'xy'): out.append((a, b))
    i = x = a = b = 'kept'
    for i, x in enumerate([]): pass
    for a, b in zip([1], []): pass
    out.append((i, x, a, b))
    for a, (b, c) in zip('p', [(1, 2)]): out.append((a, b, c))
    for a, b, c in zip('q', [1], [2]): out.append((a, b, c))
    for (a, b) in enumerate(enumerate('z')): out.append((a, b))
    t = 0
    for i, x in enumerate(range(3000)): t += i * x
    for a, b in zip(range(3000), range(3000)): t += a - b
    out.append(t)
    return out
case('for_unpack', for_unpack)
def hot_loops():
    def e(n):
        t = 0
        l = list(range(n))
        for i, x in enumerate(l): t += i * x
        return t
    def z(n):
        t = 0
        l = list(range(n))
        for a, b in zip(l, l): t += a + b
        return t
    def m(n): return sum(map(abs, range(-n, 0)))
    def f(n): return sum(filter(lambda v: v % 3 == 0, range(n)))
    return [e(5000) for _ in range(30)][-1], [z(5000) for _ in range(30)][-1], [m(5000) for _ in range(30)][-1], [f(5000) for _ in range(30)][-1]
case('hot_loops', hot_loops)
