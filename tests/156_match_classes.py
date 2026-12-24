"""match: captures, or-patterns, class patterns; match as an ordinary name."""

EXPECTED = {
    'soft1': '6',
    'soft2': '[1, 2, 3]',
    'capture': "('one', ('other', 7))",
    'mixed': "(3, 24, 9, 'AB', -7, None)",
    'or': "['small', 'small', ('num', 4), 'letter', 'falsy', 'falsy', ('pair', 9), ('pair', 8), 'other', ('num', 2.5), 'other']",
    'class': "['origin', ('on y', 3), ('on x', 4), ('diag', 2), 'point', ('circle', 5), 'seq', 'seq', 'dict', ('bool', True), ('float', 1.5), 'unknown']",
    'dotted': "('red', 'green', '?')",
    'nested': "((5, 't'), (2, [9]), 'no')",
    'no_match_args': 'EXC TypeError Circle() accepts 0 positional sub-patterns (1 given)',
    'not_class': 'EXC TypeError class pattern must refer to a class',
    'literals': "['neg', 'f', 'str', 'true', 'none', 'other']",
    'guards': "('big', 'mid', 'small')",
    'no_partial': 'keep',
    'module_capture': '3',
    'strs': "(('a', 'ab'), 'str', 'bytes', 'no')",
    'syntax_forms': "['SyntaxError', 'SyntaxError', 'SyntaxError', 'SyntaxError', 'ok', 'ok', 'ok', 'SyntaxError', 'SyntaxError']",
    'singletons': "['none', 'true', 'false', 'one', 'zero', 'one', 'zero', 'other']",
}

def case_(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

match = 5
check('soft1', match + 1)
def soft():
    match = [1, 2]
    match.append(3)
    return match
case_('soft2', soft)
def f(v):
    match v:
        case 1: return 'one'
        case x: return ('other', x)
case_('capture', lambda: (f(1), f(7)))

def g(v):
    match v:
        case (a, b): return a + b
        case [a, b, c]: return a * b * c
        case {'k': q}: return q
        case str() as s: return s.upper()
        case int(n) if n > 5: return -n
        case _: return None
case_('mixed', lambda: (g((1, 2)), g([2, 3, 4]), g({'k': 9}), g('ab'), g(7), g(2)))

def h(v):
    match v:
        case 1 | 2 | 3: return 'small'
        case 'a' | 'b': return 'letter'
        case None | False: return 'falsy'
        case [1, x] | [2, x]: return ('pair', x)
        case (int() | float()) as num: return ('num', num)
        case _: return 'other'
case_('or', lambda: [h(q) for q in (1, 3, 4, 'b', None, False, [1, 9], [2, 8], [3, 7], 2.5, 'zz')])

class Point:
    __match_args__ = ('x', 'y')
    def __init__(self, x, y):
        self.x = x; self.y = y
class Circle:
    def __init__(self, r): self.r = r

def k(v):
    match v:
        case Point(0, 0): return 'origin'
        case Point(x=0, y=yy): return ('on y', yy)
        case Point(xx, 0): return ('on x', xx)
        case Point(x=a, y=b) if a == b: return ('diag', a)
        case Point(): return 'point'
        case Circle(r=r): return ('circle', r)
        case Circle(z=1): return 'never'
        case list() | tuple(): return 'seq'
        case dict(): return 'dict'
        case bool(b): return ('bool', b)
        case float(fv): return ('float', fv)
        case _: return 'unknown'
case_('class', lambda: [k(q) for q in (Point(0, 0), Point(0, 3), Point(4, 0), Point(2, 2), Point(1, 2), Circle(5), [1], (1,), {}, True, 1.5, 'x')])

class Color:
    RED = 1
    GREEN = 2
def col(v):
    match v:
        case Color.RED: return 'red'
        case Color.GREEN: return 'green'
        case _: return '?'
case_('dotted', lambda: (col(1), col(2), col(3)))

def nest(v):
    match v:
        case {'p': Point(x=px), 'tags': [first, *_]}: return (px, first)
        case [Point(x=1) | Point(x=2) as p, *rest]: return (p.x, rest)
        case _: return 'no'
case_('nested', lambda: (nest({'p': Point(5, 6), 'tags': ['t', 'u']}), nest([Point(2, 0), 9]), nest([Point(3, 0)])))

def err1(v):
    match v:
        case Circle(a): return a
case_('no_match_args', lambda: err1(Circle(1)))
def err2(v):
    notclass = 5
    match v:
        case notclass(): return 1
case_('not_class', lambda: err2(1))
def lit(v):
    match v:
        case -1: return 'neg'
        case 1.5: return 'f'
        case 'x': return 'str'
        case True: return 'true'
        case None: return 'none'
        case _: return 'other'
case_('literals', lambda: [lit(q) for q in (-1, 1.5, 'x', True, None, 0)])
def guard(v):
    match v:
        case x if x > 10: return 'big'
        case x if x > 5: return 'mid'
        case x: return 'small'
case_('guards', lambda: (guard(20), guard(7), guard(1)))
def bind_fail():
    x = 'keep'
    match [1, 2]:
        case [x, 3]: pass
        case _: pass
    return x
case_('no_partial', bind_fail)
x = 'g'
match 3:
    case x: pass
check('module_capture', x)
def strs(v):
    match v:
        case str(s) if s.startswith('a'): return ('a', s)
        case str(): return 'str'
        case bytes(): return 'bytes'
        case _: return 'no'
case_('strs', lambda: (strs('ab'), strs('b'), strs(b'x'), strs(1)))
def syn(src):
    try:
        compile(src, '<s>', 'exec')
        return 'ok'
    except SyntaxError as e:
        return 'SyntaxError'
case_('syntax_forms', lambda: [syn('match v:\n    case x + 1:\n        pass\n'), syn('match v:\n    case f(1) + 2:\n        pass\n'), syn('match v:\n    case x:\n        pass\n    case 1:\n        pass\n'), syn('match v:\n    case _:\n        pass\n    case 1:\n        pass\n'), syn('match v:\n    case -1 | 2.5 | "s" | None | 1 + 2j:\n        pass\n'), syn('match v:\n    case a.b.c | [1, *_] | {"k": 1}:\n        pass\n'), syn('match v:\n    case x if x > 1:\n        pass\n    case y:\n        pass\n'), syn('match v:\n    case ...:\n        pass\n'), syn('match v:\n    case a < b:\n        pass\n')])
def single(v):
    match v:
        case None: return 'none'
        case True: return 'true'
        case False: return 'false'
        case 1: return 'one'
        case 0: return 'zero'
        case _: return 'other'
case_('singletons', lambda: [single(q) for q in (None, True, False, 1, 0, 1.0, 0.0, 2)])
