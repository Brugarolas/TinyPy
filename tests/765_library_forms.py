"""Underscore literals, ordering of lists, sets and frozenset, dict views, range as a sequence, and the library functions added with them."""

EXPECTED = {
    'num_underscore': '(1000, 255, 3, 10.01, 10000000000.0)',
    'dunder_class': "(True, 'str', True, 'list_iterator')",
    'list_cmp': '(True, True, True, False, True, True, True, [[1], [1, 5], [2, 1]], [1, 3])',
    'slice_obj': "([1, 3], 'ab', 1, 3, 3)",
    'iter_forms': "(1, 2, [3], 'd', [1, 2, 3])",
    'function_attrs': "((1, 'g', 'doc', (2,), False, 0), False, None, True)",
    'builtins_name': 'True',
    'sets': "([1, 2, 3, 4], [2, 3], [1], [1, 4], True, False, True, True, False, True, True, [1, 2, 3, 8, 9], [2], [2, 3], 3, True, 1, True, True, True, True, 'frozenset', 'set', ['c', 'z'], frozenset(), set(), True, [1, 2, 4], True)",
    'set_or_list': 'TypeError',
    'dicts': "(['a'], ['a', 'b', 'q', 'z'], ['b', 'z'], True, True, True, True, False, 3, {'a': 1, 'b': 2, 'c': 3}, {'a': 1, 'b': 2, 'z': 0}, True)",
    'zip_filter': '([(1, \'a\'), (2, \'b\')], [1, \'a\'], "\'a\\\\xf1\\\\u20ac\'", [], [(1, 2, 3)])',
    'zip_strict_errors': "['zip() argument 2 is longer than argument 1', 'zip() argument 2 is shorter than argument 1', 'zip() argument 3 is longer than arguments 1-2']",
    'str_bytes': "('zd', 'hippo', 'heo', {97: 'b'}, '4142', b'ABC', b'AB')",
    'int_bytes': "(256, 1, -1, b'\\x00\\xff', b'\\xff\\x00', b'\\xff\\xff', b'\\x00@\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00', True, b'\\x00')",
    'to_bytes_overflow': 'OverflowError',
    'complex_repr': '((1+2j), 2j, (2+4j), (1.5-2j), 5.0, 0j, 1.0)',
    'math_new': '(5.0, 10, 118264581564861424, 20, 6, 5, 4, 12, 5.0, 1.175201194, 1.543080635, 0.462117157, 6.283185)',
    'random_new': '(3, 3, True, True, True)',
    'range_seq': '(True, 4, 9, range(2, 5), [0, 3, 6, 9], range(1, 5, 2), True, 4, True)',
    'os_path': "('b.txt', ('x.tar', '.gz'), ('.bashrc', ''), '/a', 'a/b/c', '/b/c', False, True, '/', ('/a/b', 'c.py'), 'a/b/d', '../..', True, '/b', 'd', 'list')",
    'sys_info': "(True, True, True, 'little')",
    'functools_new': "('target', 'the doc', 3, 4, True, True, True, [3, 2, 1])",
    'enum_auto': "(2, 3, 'RED', 'Color.RED')",
    'typing_namedtuple': "(Point(x=1, y=0), 7, 7, True, True, {'x': 3, 'y': 4}, Point(x=9, y=4), ('x', 'y'), Point(x=5, y=6), 0)",
    'init_subclass': "['Sub1', 'Sub2']",
    'heapq_new': "([5, 3], [1, 3], ['aa'], [1, 2, 3, 4])",
    'copy_module': "([[1], {'k': (1, 2)}], [[1, 2], {'k': (1, 2)}], True, True, 2, 9, True, True, {1: [2]}, (1, 2), True)",
    'string_module': '(\'abc\', \'0123456789\', \'!"#$\', \'Hello World\', \'1-x-$\', \'1 $zz\')',
    'textwrap_module': "('a\\n  b\\nc', '> a\\n> b\\n', ['the quick', 'brown fox', 'jumps'], 'aa bb\\ncc', 'hello [...]')",
}

import math, random, os, sys, functools, heapq, copy, string, textwrap, collections
from enum import Enum, auto
from typing import NamedTuple, List, Optional

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

case('num_underscore', lambda: (1_000, 0x_ff, 0b1_1, 1_0.0_1, 1e1_0))
case('dunder_class', lambda: ((5).__class__ is int, 'a'.__class__.__name__, [].__class__ is list, type(iter([])).__name__))
case('list_cmp', lambda: ([1, 2] < [1, 3], [1, 2] <= [1, 2], [2] > [1, 9], [1] >= [1, 0], (1, 'a') < (1, 'b'), (3,) > (2, 9), [] < [0], sorted([[2, 1], [1, 5], [1]]), max([1, 2], [1, 3])))
case('slice_obj', lambda: (list(range(10))[slice(1, 5, 2)], 'abc'[slice(None, 2)], slice(1, 2).start, slice(3).stop, slice(1, 2, 3).step))
def iters():
    n = [0]
    def step():
        n[0] += 1
        return n[0]
    it = iter([1, 2, 3])
    return next(it), next(it, 'd'), list(it), next(it, 'd'), list(iter(step, 4))
case('iter_forms', iters)
def fattrs():
    def f(a, b=2, *, c=3):
        'doc'
    f.x = 1; f.__name__ = 'g'
    r = (f.x, f.__name__, f.__doc__, f.__defaults__, hasattr(f, 'y'), getattr(f, 'y', 0))
    del f.x
    return r, hasattr(f, 'x'), (lambda: 0).__defaults__, f.__module__ == __name__
case('function_attrs', fattrs)
case('builtins_name', lambda: type(__builtins__).__name__ in ('module', 'dict'))
def sets():
    a = {1, 2, 3}; b = frozenset([2, 3, 4])
    c = set('ab'); c |= {'c'}; c -= {'a'}; c ^= {'z', 'b'}; c &= {'c', 'z', 'q'}
    return (sorted(a | b), sorted(a & b), sorted(a - b), sorted(a ^ b), a <= {1, 2, 3, 4}, a < a, a >= {1}, a > {1}, a.issubset(b), a.issubset([1, 2, 3, 9]), a.issuperset([1]), sorted(a.union([9], (8,))), sorted(a.intersection([1, 2], [2])), sorted(a.difference([1])), len(b), 2 in b, {frozenset([1]): 1}[frozenset([1])], a.isdisjoint({7}), set('aab') == {'a', 'b'}, a == frozenset(a), hash(frozenset([1, 2])) == hash(frozenset([2, 1])), type(b | a).__name__, type(a | b).__name__, sorted(c), frozenset(), set(), frozenset([1]) == {1}, sorted(a.symmetric_difference([3, 4])), a.copy() == a)
case('sets', sets)
def setops_err():
    try: {1} | [2]
    except TypeError: return 'TypeError'
case('set_or_list', setops_err)
def dicts():
    d = {'a': 1, 'b': 2}
    e = d | {'c': 3}; d |= {'z': 0}
    return (sorted(d.keys() & {'a', 'q'}), sorted(d.keys() | {'q'}), sorted(d.keys() - {'a'}), d.items() >= {('a', 1)}, 'a' in d.keys(), ('a', 1) in d.items(), 1 in d.values(), 9 in d.values(), len(d.keys()), e, d, d.keys() == {'a', 'b', 'z'})
case('dicts', dicts)
case('zip_filter', lambda: (list(zip([1, 2], 'ab', strict=True)), list(filter(None, [0, 1, '', 'a'])), ascii('añ€'), list(zip()), list(zip([1], [2], [3]))))
def zip_strict():
    out = []
    for args in (([1], 'ab'), ([1, 2], 'a'), ([1], [2], [3, 4])):
        try: list(zip(*args, strict=True)); out.append('ok')
        except ValueError as e: out.append(str(e))
    return out
case('zip_strict_errors', zip_strict)
case('str_bytes', lambda: ('abc'.translate({97: 'z', 98: None, 99: 100}), 'hello'.translate(str.maketrans('el', 'ip')), 'hello'.translate(str.maketrans('', '', 'l')), str.maketrans({'a': 'b'}), b'AB'.hex(), bytes.fromhex('4142 43'), bytes([65, 66])))
case('int_bytes', lambda: (int.from_bytes(b'\x01\x00', 'big'), int.from_bytes(b'\x01\x00', 'little'), int.from_bytes(b'\xff', 'big', signed=True), (255).to_bytes(2, 'big'), (255).to_bytes(2, 'little'), (-1).to_bytes(2, 'big', signed=True), (2**70).to_bytes(10, 'big'), int.from_bytes((2**70).to_bytes(10, 'big'), 'big') == 2**70, (0).to_bytes(1, 'big')))
def to_bytes_err():
    try: (256).to_bytes(1, 'big')
    except OverflowError: return 'OverflowError'
case('to_bytes_overflow', to_bytes_err)
case('complex_repr', lambda: (complex(1, 2), 2j, (1 + 2j) * 2, complex(1.5, -2), abs(3 + 4j), complex(0, 0), complex(1, 2).real))
case('math_new', lambda: (math.hypot(3, 4), math.comb(5, 2), math.comb(60, 30), math.perm(5, 2), math.prod([1, 2, 3]), math.prod([], start=5), math.isqrt(17), math.lcm(4, 6), math.dist((0, 0), (3, 4)), round(math.sinh(1), 9), round(math.cosh(1), 9), round(math.tanh(0.5), 9), round(math.tau, 6)))
def rnd():
    random.seed(1); s = random.sample(range(10), 3)
    return len(s), len(set(s)), all(0 <= v < 10 for v in s), random.randrange(5) in range(5), random.randrange(2, 10, 2) in (2, 4, 6, 8)
case('random_new', rnd)
case('range_seq', lambda: (3 in range(5), len(range(0, 10, 3)), range(10)[-1], range(10)[2:5], list(range(10)[::3]), range(1, 5, 2), range(0) == range(5, 5), range(10).index(4), 7 in range(10, 0, -3)))
p = os.path
def slashes(values):
    # Windows joins with its own separator: the expected values are written with `/`
    return tuple([v.replace(os.sep, '/') if isinstance(v, str) else v for v in values])
case('os_path', lambda: slashes((p.basename('/a/b.txt'), p.splitext('x.tar.gz'), p.splitext('.bashrc'), p.dirname('/a/b'), p.join('a', 'b', 'c'), p.join('a/', '/b', 'c'), p.isfile('/nope'), p.isdir('/'), os.sep, p.split('/a/b/c.py'), p.normpath('a//b/./c/../d'), p.normpath('../a/../..'), p.isabs('/x'), p.abspath('/a/../b'), os.getenv('NOPE_X', 'd'), type(os.listdir('.')).__name__)))
case('sys_info', lambda: (sys.version_info >= (3, 0), sys.maxsize > 2**31, isinstance(sys.path, list), sys.byteorder))
def ft():
    def deco(fn):
        @functools.wraps(fn)
        def wrapper(*a): return fn(*a)
        return wrapper
    @deco
    def target(x):
        'the doc'
        return x
    @functools.total_ordering
    class T:
        def __init__(self, v): self.v = v
        def __eq__(self, o): return self.v == o.v
        def __lt__(self, o): return self.v < o.v
    key = functools.cmp_to_key(lambda a, b: b - a)
    return target.__name__, target.__doc__, target(3), target.__wrapped__(4), T(1) <= T(2), T(3) > T(2), T(2) >= T(2), sorted([3, 1, 2], key=key)
case('functools_new', ft)
class Color(Enum):
    RED = 1
    GREEN = auto()
    BLUE = auto()
case('enum_auto', lambda: (Color.GREEN.value, Color.BLUE.value, Color.RED.name, str(Color.RED)))
class Point(NamedTuple):
    x: int
    y: int = 0
def nt():
    q = Point(1); r = Point(3, y=4); a, b = r
    return q, r.x + r.y, a + b, r == (3, 4), isinstance(r, tuple), r._asdict(), r._replace(x=9), Point._fields, Point._make([5, 6]), q[1]
case('typing_namedtuple', nt)
class Base:
    registry = []
    def __init_subclass__(cls):
        Base.registry.append(cls.__name__)
class Sub1(Base): pass
class Sub2(Sub1): pass
case('init_subclass', lambda: Base.registry)
case('heapq_new', lambda: (heapq.nlargest(2, [1, 5, 3]), heapq.nsmallest(2, [4, 1, 3]), heapq.nlargest(1, ['aa', 'b'], key=len), list(heapq.merge([1, 4], [2, 3]))))
def cp():
    a = [[1], {'k': (1, 2)}]; b = copy.deepcopy(a); b[0].append(2); c = copy.copy(a)
    class Node:
        def __init__(self, v): self.v = v; self.kids = []
    n = Node(1); n.kids.append(Node(2)); m = copy.deepcopy(n); m.kids[0].v = 9; s = copy.copy(n)
    cyc = [1]; cyc.append(cyc); d = copy.deepcopy(cyc)
    return a, b, c is not a, c[0] is a[0], n.kids[0].v, m.kids[0].v, s.kids is n.kids, d[1] is d, copy.deepcopy({1: [2]}), copy.copy((1, 2)), copy.deepcopy({1, 2}) == {1, 2}
case('copy_module', cp)
case('string_module', lambda: (string.ascii_lowercase[:3], string.digits, string.punctuation[:4], string.capwords('hello wORLD'), string.Template('$a-${b}-$$').substitute(a=1, b='x'), string.Template('$a $zz').safe_substitute(a=1)))
case('textwrap_module', lambda: (textwrap.dedent('  a\n    b\n  c'), textwrap.indent('a\nb\n', '> '), textwrap.wrap('the quick brown fox jumps', 10), textwrap.fill('aa bb cc', 5), textwrap.shorten('hello  world again', 12)))


# bytearray, bytes() sources
data = bytearray(b'abc')
data.append(100)
data[0] = 65
data += b'e'
assert data == b'Abcde' and bytes(data) == b'Abcde' and len(data) == 5 and data[1] == 98
assert data[1:3] == bytearray(b'bc') and data.decode() == 'Abcde' and 100 in data
assert repr(bytearray(3)) == "bytearray(b'\\x00\\x00\\x00')" and bytearray('hi', 'utf-8') == b'hi'
assert bytes(3) == b'\x00\x00\x00' and bytes('añ', 'utf-8') == 'añ'.encode() and bytes(range(3)) == b'\x00\x01\x02'
try:
    bytearray([256])
    assert False
except ValueError:
    pass


# hashing follows the nearest __hash__
class Equal:
    def __eq__(self, other): return True


class Hashed(Equal):
    def __hash__(self): return 5


assert hash(Hashed()) == 5 and {Hashed(): 1}[Hashed()] == 1
try:
    hash(Equal())
    assert False
except TypeError:
    pass
