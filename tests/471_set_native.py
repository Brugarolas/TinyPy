"""set and frozenset (native): construction, operators and methods, comparisons, hashing, subclasses, copies."""

EXPECTED = {
    'construct': "(set(), [1, 2, 3], ['a', 'b', 'c'], [1, 2], [1, 2], [0, 1, 2], [5, 6], frozenset(), [1, 2], {7}, [8, 9])",
    'literal': "([1, 2, 3], ['(1, 2)', '2.5', 'None', 'True', 'a'], [0, 2, 4, 6], [1, 2, 3], <class 'set'>, <class 'set'>, <class 'frozenset'>)",
    'repr': '(\'set()\', \'{1}\', \'frozenset()\', "frozenset({\'a\'})", "{\'x\'}", [\'{2}\', \'frozenset({2})\'])',
    'len_in': '(3, True, False, False, True, True, True, 2)',
    'unhashable': "['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', {frozenset({1})}]",
    'ops': "([2, 3], [1, 2, 3], [1, 3], [1, 2, 4], [1, 2], 'set', 'frozenset', 'frozenset')",
    'op_errors': "['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError']",
    'methods': "([1, 2, 3, 4], [3], [3], [1, 3], True, False, True, False, True, False, [1], [1, 2], [1, 2, 3], 'frozenset')",
    'compare': '(True, True, False, True, False, True, True, False, True, True, True, False, True, True, True)',
    'mutate': '[1, 4, \'KeyError(99)\', True, 1, 0, "KeyError(\'pop from an empty set\')", [\'0\', \'1\', \'2\', \'3\', \'a\', \'b\'], [3, 4], [4], [5], ([5], True), ([1, 2], False, [1])]',
    'iteration': "([1, 2, 3], True, 'RuntimeError', ['e', 'h', 'l', 'o'], [1], 6, 9, ['1', '2'], False, True, [(0, 5), (1, 6)])",
    'hashing': "(True, 'x', True, 2, True, True, 1)",
    'copies': "(['(2, 3)', '1'], ['(2, 3)', '1', '9'], True, [1, 2], True, [True], [1, 2], frozenset({1}), 'frozenset', {'k': {1}, 'l': [frozenset({2})]})",
    'subclass': "([1, 2, 3], 't', 5, [2, 4, 6], True, 'set', 'S({1})', 'S()', 'F({1})', True, True, 0, True, 'set', 'S', [1, 2, 3], 't', True)",
    'dict_views': "(['a'], ['a', 'b', 'c'], ['b'], [('a', 1)], True, 'set')",
    'match_sets': "[('set', [1, 2]), ('frozenset', [1]), 'other']",
    'big': '(13333, 6667, 26666, 6666, 19999, True, False, 97, 3000)',
    'custom_keys': '(30, True, False, 1, 3)',
    'bool_misc': "(False, True, True, [], (1,), False, False, False, True, 'set', 'frozenset', True)",
}

import copy, pickle

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

def srt(s): return sorted(s)
case('construct', lambda: (set(), srt(set([3, 1, 2, 1])), srt(set('abca')), srt(set((1, 2))), srt(set({1: 'a', 2: 'b'})), srt(set(range(3))), srt(set(x for x in [5, 5, 6])), frozenset(), srt(frozenset([1, 2, 2])), set(frozenset([7])), srt(frozenset({8, 9}))))
case('literal', lambda: (srt({1, 2, 3}), srt(map(str, {(1, 2), 'a', 2.5, None, True})), srt({x * 2 for x in range(4)}), srt({*[1, 2], *(2, 3)}), type({1}), type(set()), type(frozenset())))
case('repr', lambda: (repr(set()), repr({1}), repr(frozenset()), repr(frozenset(['a'])), str({'x'}), [repr(s) for s in ({2}, frozenset({2}))]))
case('len_in', lambda: (len({1, 2, 3}), 2 in {1, 2}, 5 in {1, 2}, 'a' not in {'a'}, (1, 2) in {(1, 2)}, 1.0 in {1}, True in {1}, len(frozenset('aab'))))
def unhashable():
    out = []
    for fn in (lambda: {[1]}, lambda: set([[1]]), lambda: {1}.add([2]), lambda: [1] in {1}, lambda: {{1}}, lambda: hash({1}), lambda: {frozenset({1})}):
        try:
            out.append(fn())
        except TypeError as e:
            out.append('TypeError')
    return out
case('unhashable', unhashable)
case('ops', lambda: (srt({1, 2, 3} & {2, 3, 4}), srt({1, 2} | {2, 3}), srt({1, 2, 3} - {2}), srt({1, 2, 3} ^ {3, 4}), srt({1} | frozenset({2})), type({1} | frozenset({2})).__name__, type(frozenset({1}) | {2}).__name__, type(frozenset({1}) & {1}).__name__))
def op_errors():
    out = []
    for fn in (lambda: {1} | [2], lambda: {1} & (1,), lambda: {1} - 'a', lambda: {1} ^ {1: 2}, lambda: [1] | {1}, lambda: {1} < [1], lambda: {1} >= 5):
        try:
            out.append(fn())
        except TypeError:
            out.append('TypeError')
    return out
case('op_errors', op_errors)
case('methods', lambda: (srt({1, 2}.union([2, 3], (4,), 'a' * 0)), srt({1, 2, 3}.intersection([2, 3], {3, 9})), srt({1, 2, 3}.difference([1], (2,))), srt({1, 2}.symmetric_difference([2, 3])), {1, 2}.isdisjoint([3]), {1, 2}.isdisjoint((2,)), {1}.issubset([1, 2]), {1, 3}.issubset({1, 2}), {1, 2}.issuperset([1]), {1}.issuperset((1, 2)), srt({1}.union()), srt({1, 2}.intersection()), srt(frozenset({1, 2}).union({3})), type(frozenset({1}).union([2])).__name__))
case('compare', lambda: ({1, 2} == {2, 1}, {1} == frozenset({1}), {1} != {1}, {1} != {2}, {1} == [1], {1} != [1], {1} <= {1}, {1} < {1}, {1} < {1, 2}, {1, 2} > {1}, {1, 2} >= {1, 2}, {1, 3} <= {1, 2}, frozenset() < {0}, {1} == {1.0}, set() == frozenset()))
def mutate():
    s = {1, 2, 3}
    s.add(4); s.add(1); s.discard(9); s.discard(2); s.remove(3)
    a = srt(s)
    try:
        s.remove(99)
    except KeyError as e:
        a.append(repr(e))
    p = s.pop(); a.append(p in (1, 4)); a.append(len(s))
    s.clear(); a.append(len(s))
    try:
        s.pop()
    except KeyError as e:
        a.append(repr(e))
    s.update([1, 2], {3}, 'ab', range(2)); a.append(srt(str(x) for x in s))
    t = {1, 2, 3, 4}
    t.intersection_update([2, 3, 4, 5], {3, 4}); a.append(srt(t))
    t.difference_update([3], ()); a.append(srt(t))
    t.symmetric_difference_update([4, 5]); a.append(srt(t))
    u = {1, 2}; ident = u
    u |= {3}; u &= {2, 3, 4}; u -= {2}; u ^= {3, 5}
    a.append((srt(u), u is ident))
    f = frozenset({1}); g = f
    f |= {2}
    a.append((srt(f), f is g, srt(g)))
    return a
case('mutate', mutate)
def iteration():
    s = {3, 1, 2}
    order = list(s)
    it = iter(s)
    first = next(it)
    try:
        for x in s:
            s.add(x + 10)
    except RuntimeError as e:
        err = 'RuntimeError'
    else:
        err = None
    return sorted(order), first in order, err, sorted(set('hello')), [x for x in frozenset([1])], sum({1, 2, 3}), max({4, 9}), sorted(map(str, {1, 2})), any({0}), all({1, 2}), list(enumerate(sorted({5, 6})))
case('iteration', iteration)
def hashing():
    a = frozenset([1, 2, 3]); b = frozenset([3, 2, 1])
    d = {a: 'x'}
    return hash(a) == hash(b), d[b], a in {b}, len({a, b, frozenset()}), hash(frozenset()) == hash(frozenset([])), isinstance(hash(a), int), {frozenset({1}): 1}[frozenset([1])]
case('hashing', hashing)
def copies():
    s = {1, (2, 3)}
    c = s.copy(); c.add(9)
    f = frozenset({1})
    return sorted(map(str, s)), sorted(map(str, c)), f.copy() is f, srt(copy.copy({1, 2})), copy.copy(f) is f, srt(copy.deepcopy({1, (2, 3)}) == s for _ in [0]), srt(pickle.loads(pickle.dumps({1, 2}))), pickle.loads(pickle.dumps(frozenset({1}))), type(pickle.loads(pickle.dumps(frozenset({1})))).__name__, pickle.loads(pickle.dumps({'k': {1}, 'l': [frozenset({2})]}))
case('copies', copies)
def subclass():
    class S(set):
        def __init__(self, items=(), tag=None):
            super().__init__(items)
            self.tag = tag
        def doubled(self): return sorted(x * 2 for x in self)
    class F(frozenset):
        pass
    s = S([1, 2], tag='t')
    s.add(3); s.extra = 5
    f = F([1, 2])
    t = S()
    u = s | {9}
    c = copy.copy(s)
    return sorted(s), s.tag, s.extra, s.doubled(), isinstance(s, set), type(u).__name__, repr(S([1])), repr(S()), repr(F([1])), isinstance(f, frozenset), hash(f) == hash(frozenset([1, 2])), len(t), s == {1, 2, 3}, type(s.copy()).__name__, type(c).__name__, sorted(c), c.tag, f == {1, 2}
case('subclass', subclass)
def dict_views():
    d = {'a': 1, 'b': 2}
    return sorted(d.keys() & {'a', 'z'}), sorted(d.keys() | {'c'}), sorted(d.keys() - {'a'}), sorted(d.items() & {('a', 1)}), d.keys() == {'a', 'b'}, type(d.keys() & {'a'}).__name__
case('dict_views', dict_views)
def match_sets():
    out = []
    for v in ({1, 2}, frozenset({1}), [1]):
        match v:
            case set(s): out.append(('set', sorted(s)))
            case frozenset(s): out.append(('frozenset', sorted(s)))
            case _: out.append('other')
    return out
case('match_sets', match_sets)
def big():
    s = set(range(20000))
    t = set(range(10000, 30000))
    for i in range(0, 20000, 3): s.discard(i)
    return len(s), len(s & t), len(s | t), len(s - t), len(s ^ t), 19999 in s, 3 in s, len({i % 97 for i in range(5000)}), len(set(str(i) for i in range(3000)))
case('big', big)
class Weird:
    def __init__(self, v): self.v = v
    def __hash__(self): return self.v % 3
    def __eq__(self, o): return isinstance(o, Weird) and self.v == o.v
case('custom_keys', lambda: (len({Weird(i) for i in range(30)}), Weird(4) in {Weird(4)}, Weird(7) in {Weird(4)}, len({Weird(1), Weird(1)}), len({Weird(i) for i in range(9)} - {Weird(i) for i in range(3, 9)})))
case('bool_misc', lambda: (bool(set()), bool({0}), not frozenset(), list(set()), tuple(frozenset([1])), set() is set(), isinstance({1}, frozenset), isinstance(frozenset(), set), issubclass(set, object), set.__name__, frozenset.__name__, callable(set)))
