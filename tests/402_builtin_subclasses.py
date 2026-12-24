"""Classes derived from list and tuple, namedtuple, type(name, bases, namespace)."""

EXPECTED = {
    'list_subclass': "([1, 2, 3], 3, 3, 'x', True, True, True, [1, 2, 3, 4], 'list', [1, 2, 3], 1, [2, 3], True, [3, 2, 1], '[1, 2, 3]', False)",
    'list_subclass_init': "([1, 7, 7, 9], 'Sized(3)', 3, 24, [2, 14, 14, 18], [], [2, 1, 0], 0, 1, 3, [1, 2, 1, 2])",
    'tuple_subclass': "((1, 2), 1, (2, 1), True, True, True, True, 2, 3, (1, 2, 3), [1, 2], 2, 1, True, 2, 'Pair', (1, 2), (1, 2, 1, 2))",
    'tuple_subclass_plain': '((1, 2), (), 3, True, True)',
    'namedtuple': "(P(x=1, y=2), 1, 3, True, True, 'P', ('x', 'y'), 3, P(x=5, y=2), {'x': 1, 'y': 2}, P(x=7, y=8), Q(a=1, b=2, c=5), 3, True, P(x=1, y=5), 2, (1, 2, 3), 2, 'v', [1, 2])",
    'type3': "('X', 1, 8, 2, 1, 3, True, True, True, <class 'int'>, 'str')",
    'type3_exception': "('boom', 7, True)",
}

import collections
def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

class Stack(list):
    def push(self, v):
        self.append(v)
        return self
    def top(self): return self[-1]
def l1():
    s = Stack([1, 2]); s.push(3); s.tag = 'x'
    return s, len(s), s.top(), s.tag, isinstance(s, list), s == [1, 2, 3], [1, 2, 3] == s, s + [4], type(s + [4]).__name__, list(s), s[0], s[1:], 2 in s, sorted(s, reverse=True), repr(s), bool(Stack())
case('list_subclass', l1)
class Sized(list):
    def __init__(self, n, fill=0):
        super().__init__([fill] * n)
        self.n = n
    def __repr__(self): return 'Sized(%d)' % self.n
def l2():
    s = Sized(3, 7); s[0] = 1; s.extend([9]); s.sort()
    e = Stack(); e2 = Stack(range(3)); e2.reverse()
    return list(s), repr(s), s.n, sum(s), [v * 2 for v in s], list(e), list(e2), e2.pop(), e2.index(1), len(Stack('abc')), Stack((1, 2)) * 2
case('list_subclass_init', l2)
class Pair(tuple):
    def __new__(cls, a, b): return tuple.__new__(cls, (a, b))
    @property
    def first(self): return self[0]
    def swap(self): return Pair(self[1], self[0])
def t1():
    p = Pair(1, 2); a, b = p
    return p, p.first, p.swap(), isinstance(p, tuple), p == (1, 2), (1, 2) == p, hash(p) == hash((1, 2)), len(p), a + b, p + (3,), list(p), p[1], {p: 1}[(1, 2)], p < (1, 3), max(p), type(p).__name__, tuple(p), p * 2
case('tuple_subclass', t1)
class T2(tuple): pass
case('tuple_subclass_plain', lambda: (T2([1, 2]), T2(), len(T2('abc')), T2((1,)) == (1,), isinstance(T2(), tuple)))
def n1():
    P = collections.namedtuple('P', 'x y')
    p = P(1, y=2); a, b = p
    Q = collections.namedtuple('Q', ['a', 'b', 'c'], defaults=[5])
    return p, p[0], a + b, p == (1, 2), isinstance(p, tuple), P.__name__, P._fields, p.x + p.y, p._replace(x=5), p._asdict(), P._make([7, 8]), Q(1, 2), Q(1, 2, 3).c, hash(p) == hash((1, 2)), sorted([P(2, 1), P(1, 5)])[0], len(p), p + (3,), max(p), {p: 'v'}[(1, 2)], list(p)
case('namedtuple', n1)
def ty():
    X = type('X', (), {'a': 1, 'double': lambda self, v: v * 2})
    Y = type('Y', (X,), {'b': 2})
    y = Y(); y.c = 3
    return X.__name__, X.a, X().double(4), Y.b, Y.a, y.c, isinstance(y, X), Y.__mro__[1] is X, type(y) is Y, type(5), type('s').__name__
case('type3', ty)
def ty2():
    E = type('E', (Exception,), {'code': 7})
    try: raise E('boom')
    except E as e: return str(e), e.code, isinstance(e, Exception)
case('type3_exception', ty2)
