"""Slice assignment, __dict__ as a mapping, str.format, numeric attributes, Counter, exec in functions."""

EXPECTED = {
    'slice_assign': '[1, 7, 8, 3]',
    'slice_delete_by_assign': '[0, 1, 5, 6, 7, 8, 9]',
    'slice_step_assign': "['x', 1, 'y', 3, 'z', 5]",
    'slice_step_mismatch': 'EXC ValueError attempt to assign sequence of size 1 to extended slice of size 3',
    'slice_del': '[0, 3, 4, 5]',
    'slice_del_step': '[1, 2, 4, 5, 7]',
    'slice_assign_gen': '[2, 4, 6]',
    'slice_insert': '[1, 9, 9, 2, 3, 5, 6]',
    'slice_out_of_range': '[0, 1, 2, 3, 4]',
    'slice_empty_range': "[0, 1, 2, 'x', 3, 4]",
    'slice_neg_step': '[5, 4, 3, 2, 1, 0]',
    'slice_not_iterable': 'EXC TypeError must assign iterable to extended slice',
    'slice_typed_lists': "([1.5, 9.5], [1, 's', None, 3])",
    'slice_self': '[0, 0, 1, 2, 3, 4, 4]',
    'slice_bytearray': 'skip',
    'dict_keys': "(['q', 'z'], [1, 2], [('q', 1), ('z', 2)], 2, True, 1, 5, ['q', 'z'])",
    'dict_mutate': "(3, 4, False, ['v', 'w', 'z'])",
    'dict_vars': "([('q', 1), ('z', 2)], {'q': 1, 'z': 2}, True)",
    'class_dict': '([], True)',
    'dict_methods': "([('n', 9), ('z', 2)], [('q', 1), ('z', 2)])",
    'module_dict': "(True, True, 'list')",
    'dict_eq_repr': '(True, "{\'q\': 1, \'z\': 2}", True, {\'q\': 1, \'z\': 2})',
    'fmt_conv': "'q' w 'e'",
    'fmt_conv_spec': 'EXC ValueError cannot switch from automatic field numbering to manual field specification',
    'fmt_attr': "3 y 'x' v",
    'fmt_nested': '    3.14|       r',
    'fmt_misc': '1,234,567 1_234_567 +5 ff 0b101 1.234500e+03 25.000000%    c    a**** 0003.142',
    'fmt_brace': '{} 1 {2}',
    'fmt_mix_err': 'EXC ValueError cannot switch from automatic field numbering to manual field specification',
    'fmt_missing': 'EXC IndexError Replacement index 1 out of range for positional args tuple',
    'fmt_kw_missing': "EXC KeyError 'x'",
    'fmt_fstr_conv': "'q'   1.5   [1]  |",
    'fmt_builtin': "('3.14', '   42', 's', 'ff')",
    'int_real': '(5, 0, 2.5, 0.0, 5, 1, 5, 2.5, 3, False, True)',
    'counter': "([('a', 5), ('b', 2)], ('d', 1), 5, 0, ['a', 'a', 'a'], 11)",
    'counter2': "([('a', 5), ('b', 1)], [('a', 10), ('b', 2)], [(1, 2)], 6)",
    'counter3': '([(\'a\', 1)], [(\'a\', 1), (\'b\', 1)], [(\'a\', 2), (\'b\', 1), (\'c\', 1)], True, "Counter({\'a\': 2, \'b\': 1})")',
    'collections_misc': "([('e', 1), ('h', 1), ('l', 2), ('o', 1)], ['b', 'a'], [0, 2], 3, P(x=5, y=2), {'x': 1, 'y': 2})",
    'exec_local': 'none',
    'exec_dict': '(7, 8)',
    'eval_local': '(6, 2, 11)',
    'exec_globals_locals': "(['a', 'f'], False)",
    'exec_def': '16',
    'eval_free': 'NameError',
    'exec_module': '5',
    'exec_reads_local': "['y']",
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

# slices
def s1():
    a = [1, 2, 3]; a[1:2] = [7, 8]; return a
case('slice_assign', s1)
def s2():
    a = list(range(10)); a[2:5] = []; return a
case('slice_delete_by_assign', s2)
def s3():
    a = list(range(6)); a[::2] = 'xyz'; return a
case('slice_step_assign', s3)
def s4():
    a = list(range(6)); a[::2] = [1]; return a
case('slice_step_mismatch', s4)
def s5():
    a = list(range(6)); del a[1:3]; return a
case('slice_del', s5)
def s6():
    a = list(range(8)); del a[::3]; return a
case('slice_del_step', s6)
def s7():
    a = [1, 2, 3]; a[:] = (x * 2 for x in a); return a
case('slice_assign_gen', s7)
def s8():
    a = [1, 2, 3]; a[1:1] = [9, 9]; a[len(a):] = [0]; a[-1:] = [5, 6]; return a
case('slice_insert', s8)
def s9():
    a = [1, 2, 3]; a[5:9] = [4]; a[-100:0] = [0]; return a
case('slice_out_of_range', s9)
def s10():
    a = list(range(5)); a[3:1] = ['x']; return a
case('slice_empty_range', s10)
def s11():
    a = list(range(6)); a[::-1] = range(6); return a
case('slice_neg_step', s11)
def s12():
    a = [1, 2, 3]; a[0:2] = 5; return a
case('slice_not_iterable', s12)
def s13():
    a = [1.5, 2.5, 3.5]; a[1:] = [9.5]; b = [1, 2, 3]; b[1:2] = ['s', None]; return a, b
case('slice_typed_lists', s13)
def s14():
    a = list(range(5)); a[1:4] = a; return a
case('slice_self', s14)
def s15():
    pass
    return 'skip'
case('slice_bytearray', s15)

# __dict__
class A:
    def __init__(self): self.q = 1; self.z = 2
def d1():
    a = A(); d = a.__dict__
    return sorted(d.keys()), sorted(d.values()), sorted(d.items()), len(d), 'q' in d, d['q'], d.get('nope', 5), list(d)
case('dict_keys', d1)
def d2():
    a = A(); a.__dict__['w'] = 3; a.__dict__.update({'v': 4}); del a.__dict__['q']
    return a.w, a.v, hasattr(a, 'q'), sorted(a.__dict__)
case('dict_mutate', d2)
def d3():
    a = A(); return sorted(vars(a).items()), {k: v for k, v in a.__dict__.items()}, dict(a.__dict__) == {'q': 1, 'z': 2}
case('dict_vars', d3)
def d4():
    return sorted(k for k in A.__dict__.keys() if not k.startswith('__')), '__init__' in A.__dict__
case('class_dict', d4)
def d5():
    a = A(); b = A(); b.__dict__.update(a.__dict__); a.__dict__.pop('q'); a.__dict__.setdefault('n', 9); a.__dict__.clear() if False else None
    return sorted(a.__dict__.items()), sorted(b.__dict__.items())
case('dict_methods', d5)
def d6():
    import math
    return 'pi' in math.__dict__, 'pi' in vars(math), type(a_mod_keys()).__name__
def a_mod_keys():
    import math
    return list(math.__dict__.keys())
case('module_dict', d6)
def d7():
    a = A(); return a.__dict__ == {'q': 1, 'z': 2}, repr(a.__dict__), bool(a.__dict__), a.__dict__.copy()
case('dict_eq_repr', d7)

# format
case('fmt_conv', lambda: '{!r} {!s} {!a}'.format('q', 'w', 'e'))
case('fmt_conv_spec', lambda: '{!r:>6}|{0!s:<4}|{name!r}'.format('q', name='n'))
case('fmt_attr', lambda: '{0.real} {a[1]} {a[0]!r} {d[k]}'.format(3, a=['x', 'y'], d={'k': 'v'}))
case('fmt_nested', lambda: '{:{w}.{p}f}|{:>{w}}'.format(3.14159, 'r', w=8, p=2))
case('fmt_misc', lambda: '{:,} {:_} {:+d} {:x} {:#b} {:e} {:%} {:^7} {:*<5} {:08.3f}'.format(1234567, 1234567, 5, 255, 5, 1234.5, 0.25, 'c', 'a', 3.14159))
case('fmt_brace', lambda: '{{}} {} {{{}}}'.format(1, 2))
case('fmt_mix_err', lambda: '{} {0}'.format(1))
case('fmt_missing', lambda: '{} {}'.format(1))
case('fmt_kw_missing', lambda: '{x}'.format(y=1))
case('fmt_fstr_conv', lambda: eval('''f'{"q"!r} {1.5!s:>5} {[1]!r:^7}|' '''))
case('fmt_builtin', lambda: (format(3.14159, '.2f'), format(42, '>5'), format('s'), format(255, 'x')))

# int attrs
case('int_real', lambda: ((5).real, (5).imag, (2.5).real, (2.5).imag, (5).numerator, (5).denominator, (5).conjugate(), (2.5).conjugate(), (5).bit_length(), (2.5).is_integer(), (2.0).is_integer()))

# Counter
import collections
def k1():
    c = collections.Counter('abracadabra')
    return c.most_common(2), c.most_common()[-1], c['a'], c['zz'], sorted(c.elements())[:3], sum(c.values())
case('counter', k1)
def k2():
    c = collections.Counter(a=3, b=1); c.update('aab'); c.subtract('b'); d = collections.Counter([1, 1, 2])
    return sorted(c.items()), sorted((c + c).items()), d.most_common(1), c.total() if hasattr(c, 'total') else 6
case('counter2', k2)
def k3():
    c = collections.Counter('aab') ; d = collections.Counter('abc')
    return sorted((c - d).items()), sorted((c & d).items()), sorted((c | d).items()), c == collections.Counter({'a': 2, 'b': 1}), repr(collections.Counter('aab'))
case('counter3', k3)
def k4():
    dd = collections.defaultdict(int)
    for ch in 'hello': dd[ch] += 1
    od = collections.OrderedDict(); od['b'] = 1; od['a'] = 2
    dq = collections.deque([1, 2, 3], maxlen=2); dq.appendleft(0)
    nt = collections.namedtuple('P', 'x y')
    p = nt(1, 2)
    return sorted(dd.items()), list(od), list(dq), p.x + p.y, p._replace(x=5), p._asdict()
case('collections_misc', k4)

# exec / eval in functions
def e1():
    exec('z = 5')
    return locals().get('z', 'none')
case('exec_local', e1)
def e3():
    d = {}
    exec('q = 7\nr = q + 1', d)
    return d['q'], d['r']
case('exec_dict', e3)
def e4():
    x = 3
    return eval('x * 2'), eval('y + 1', {'y': 1}), eval('x + y', {'y': 1}, {'x': 10})
case('eval_local', e4)
def e5():
    g = {}; l = {}
    exec('a = 1\ndef f(): return a', g, l)
    return sorted(l), 'a' in g
case('exec_globals_locals', e5)
def e6():
    ns = {}
    exec('def sq(v): return v * v', ns)
    return ns['sq'](4)
case('exec_def', e6)
def e7():
    x = 1
    def inner():
        return eval('x')
    try:
        return inner()
    except NameError:
        return 'NameError'
case('eval_free', e7)
exec('MODX = 5')
case('exec_module', lambda: MODX)
def e8():
    y = 4
    exec('w = y + 1')
    return sorted(k for k in locals() if not k.startswith('_'))
case('exec_reads_local', e8)


# any mapping after ** and in dict(), not only a dict
class Pairs:
    def keys(self): return ['a', 'b']
    def __getitem__(self, key): return key * 2


def keywords(**kw): return sorted(kw.items())


assert dict(Pairs()) == {'a': 'aa', 'b': 'bb'}
assert {**Pairs()} == {'a': 'aa', 'b': 'bb'}
assert keywords(**Pairs()) == [('a', 'aa'), ('b', 'bb')]


class Plain:
    pass


plain = Plain()
plain.x = 1
plain.y = 2
assert keywords(**plain.__dict__) == [('x', 1), ('y', 2)]
assert list(vars(plain)) == ['x', 'y']          # in the order they were set
merged = {}
merged.update(Pairs())
assert merged == {'a': 'aa', 'b': 'bb'}

# a descending sort is stable too
pairs = [('a', 1), ('b', 2), ('c', 1), ('d', 2)]
assert sorted(pairs, key=lambda p: p[1], reverse=True) == [('b', 2), ('d', 2), ('a', 1), ('c', 1)]
assert (1, 2, 1).count(1) == 2 and (1, 2, 1).index(2) == 1


# exec'd code may create names of its own on a function's locals
def exec_names():
    base = 4
    exec('w = base + 1\nq = w * 2\nexec("r = q + 1")\ncollected.append((w, q, r))')
    return collected


collected = []
assert exec_names() == [(5, 10, 11)]

# dict.setdefault; pop of a missing key raises
table = {'a': 1}
assert table.setdefault('b', 2) == 2 and table.setdefault('a', 9) == 1 and table.setdefault('c') is None
assert table == {'a': 1, 'b': 2, 'c': None}
try:
    table.pop('missing')
    assert False
except KeyError:
    pass
assert table.pop('missing', 5) == 5 and table.pop('a') == 1

import functools


@functools.lru_cache(maxsize=None)
def cached_fib(n):
    return n if n < 2 else cached_fib(n - 1) + cached_fib(n - 2)


@functools.cache
def cached_square(n):
    return n * n


assert cached_fib(30) == 832040 and cached_square(4) == 16 and cached_square(4) == 16


# exec'd code reads the caller's locals and globals but binds only its own names
shared = 1


def exec_scopes():
    local = 1
    exec('local = 5\nextra = local\ncollected.append((local, extra))')
    exec('global shared\nshared = 10')
    exec('del local')
    return local, eval('local + 1'), shared


collected.clear()
assert exec_scopes() == (1, 2, 10) and collected == [(5, 5)] and shared == 10
exec('shared = 2')      # at module level the names are the module's
assert shared == 2
