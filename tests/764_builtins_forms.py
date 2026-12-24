"""f'{x=}', sum/map/min/max forms, sys streams, print(file=), dataclasses, itertools."""

EXPECTED = {
    'f_debug': "x=5 x = 5 name='ab' name=ab x=   5 x + 1=6 len(name)=2",
    'sum_start': '(13, 5, [1, 2], 1.0, 7)',
    'map_multi': "([4, 6], ['0', '1', '2'], [15, 48], [4, 9])",
    'minmax_default': "(0, 'e', 3, 4, 1, None)",
    'minmax_empty': 'EXC ValueError max() iterable argument is empty',
    'sys_streams': "('int', True, True)",
    'print_file': 'a-1!\nb\n<flush>\nn\n',
    'index_errors': "['list index out of range', 'tuple index out of range', 'string index out of range', 'pop index out of range', 'pop from empty list', 'list assignment index out of range', 'list assignment index out of range']",
    'dataclass_field': '("P(x=1, y=2, tags=[\'t\'])", False, [], 7, True, [\'x\', \'y\', \'tags\', \'hidden\'], {\'x\': 1, \'y\': 2, \'tags\': [\'t\'], \'hidden\': 7}, (1, 2, [], 7), 5, True, False)',
    'dataclass_frozen_order': '(\'frozen\', True, 1, True, 1, "V(a=2, b=\'a\')", True, True)',
    'dataclass_inherit': '("Derived(i=1, j=2, k=\'x\')", 3, "Derived(i=3, j=0, k=\'d\')", 3, (1, 2, \'x\'), (\'i\', \'j\', \'k\'))',
    'dataclass_errors': "['ValueError', 'TypeError', 'TypeError', 'TypeError', 'TypeError']",
    'it_basic': "([1, 2, 3, 'a'], [1, 2, 3], [5, 7, 9], ['b', 'd'], ['a', 'b', 'a', 'b', 'a'], ['x', 'x'], [0, 1, 2])",
    'it_acc': '([1, 3, 6], [1, 2, 6], [10, 11, 13], [])',
    'it_comb': "([('a', 1), ('a', 2), ('b', 1), ('b', 2)], [('a', 'a'), ('a', 'b'), ('b', 'a')], [(1, 2), (1, 3), (2, 1), (2, 3), (3, 1), (3, 2)], [('a', 'b'), ('a', 'c'), ('a', 'd'), ('b', 'c'), ('b', 'd'), ('c', 'd')], [('a', 'a'), ('a', 'b'), ('b', 'b')], 24)",
    'it_filter': "([1, 2], [5, 1], [0, 2, 4], ['a', 'c'], [8, 9])",
    'it_group': "([('a', ['a', 'a']), ('b', ['b', 'b', 'b']), ('c', ['c'])], [(1, 2), (0, 2), (1, 1)], [('a', 1), ('b', '-')], [('a', 'b'), ('b', 'c'), ('c', 'd')], [[1, 2], [1, 2]])",
    'it_batched': "[('a', 'b'), ('c', 'd'), ('e',)]",
    'fmt_group_zero': '00,001,234|0,001,234|-000,001,234|0,000,001,234.50',
    'sys_exit': "('SystemExit', (3,))",
}

import sys, itertools, functools
from dataclasses import dataclass, field, fields, asdict, astuple, replace, is_dataclass, FrozenInstanceError

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

x = 5; name = 'ab'
case('f_debug', lambda: f'{x=} {x = } {name=} {name=!s} {x=:>4} {x + 1=} {len(name)=}')
case('sum_start', lambda: (sum([1, 2], 10), sum([], 5), sum([[1], [2]], []), sum((0.5, 0.5)), sum(range(4), start=1)))
case('map_multi', lambda: (list(map(lambda a, b: a + b, [1, 2], [3, 4])), list(map(str, range(3))), list(map(lambda a, b, c: a * b * c, [1, 2], [3, 4], [5, 6, 7])), list(map(pow, [2, 3], [2, 2]))))
case('minmax_default', lambda: (max([], default=0), min((), default='e'), max([3, 1], default=9), min([4, 2], key=lambda v: -v), max(1, 2, key=lambda v: -v), max([], default=None)))
case('minmax_empty', lambda: max([]))
def streams():
    sys.stdout.write('')
    sys.stderr.flush()
    return type(sys.stdout.write('')).__name__, sys.stdout.isatty() in (True, False), hasattr(sys.stdin, 'readline')
case('sys_streams', streams)
class Sink:
    def __init__(self): self.parts = []
    def write(self, s): self.parts.append(s); return len(s)
    def flush(self): self.parts.append('<flush>')
def pfile():
    s = Sink()
    print('a', 1, sep='-', end='!\n', file=s)
    print('b', file=s, flush=True)
    print(file=s)
    print('n', sep=None, end=None, file=s)
    return ''.join(s.parts)
case('print_file', pfile)
def idx():
    out = []
    for fn in (lambda: [][1], lambda: (1,)[5], lambda: 'ab'[9], lambda: [1].pop(3), lambda: [].pop()):
        try: fn()
        except IndexError as e: out.append(str(e))
    try:
        a = [1]; a[4] = 0
    except IndexError as e: out.append(str(e))
    try:
        a = [1]; del a[4]
    except IndexError as e: out.append(str(e))
    return out
case('index_errors', idx)

@dataclass
class P:
    x: int
    y: int = 2
    tags: list = field(default_factory=list)
    hidden: int = field(default=7, repr=False, compare=False)
def dc1():
    p = P(1); q = P(1, 2); p.tags.append('t')
    return repr(p), p == q, q.tags, p.hidden, P(1, hidden=9) == P(1), [f.name for f in fields(P)], asdict(p), astuple(q), replace(p, x=5).x, is_dataclass(p), is_dataclass(int)
case('dataclass_field', dc1)
@dataclass(frozen=True, order=True)
class V:
    a: int
    b: str = 'z'
def dc2():
    v = V(1); w = V(2, 'a')
    try:
        v.a = 5
        r = 'assigned'
    except FrozenInstanceError:
        r = 'frozen'
    return r, v < w, sorted([w, v])[0].a, hash(v) == hash(V(1)), {v: 1}[V(1)], repr(w), v == V(1), v != w
case('dataclass_frozen_order', dc2)
@dataclass
class Base:
    i: int
    j: int = 0
@dataclass
class Derived(Base):
    k: str = 'd'
    def __post_init__(self): self.total = self.i + self.j
def dc3():
    d = Derived(1, 2, 'x'); e = Derived(i=3)
    m = None
    match d:
        case Derived(i, j, k): m = (i, j, k)
    return repr(d), d.total, repr(e), e.total, m, Derived.__match_args__
case('dataclass_inherit', dc3)
def dc4():
    out = []
    for src in ("@dataclass\nclass A:\n    x: list = []\n", "@dataclass\nclass B:\n    x: int = 1\n    y: int\n"):
        try:
            exec(src, {'dataclass': dataclass}); out.append('ok')
        except (ValueError, TypeError) as e:
            out.append(type(e).__name__)
    try: P()
    except TypeError: out.append('TypeError')
    try: P(1, 2, [], 3, 4)
    except TypeError: out.append('TypeError')
    try: P(1, z=3)
    except TypeError: out.append('TypeError')
    return out
case('dataclass_errors', dc4)

it = itertools
case('it_basic', lambda: (list(it.chain([1], (2, 3), 'a')), list(it.chain.from_iterable([[1], [2, 3]])), list(it.islice(it.count(5, 2), 3)), list(it.islice('abcdef', 1, 5, 2)), list(it.islice(it.cycle('ab'), 5)), list(it.repeat('x', 2)), list(it.islice(range(10), 3))))
case('it_acc', lambda: (list(it.accumulate([1, 2, 3])), list(it.accumulate([1, 2, 3], lambda a, b: a * b)), list(it.accumulate([1, 2], initial=10)), list(it.accumulate([]))))
case('it_comb', lambda: (list(it.product('ab', [1, 2])), list(it.product('ab', repeat=2))[:3], list(it.permutations([1, 2, 3], 2)), list(it.combinations('abcd', 2)), list(it.combinations_with_replacement('ab', 2)), len(list(it.permutations(range(4))))))
case('it_filter', lambda: (list(it.takewhile(lambda v: v < 3, [1, 2, 5, 1])), list(it.dropwhile(lambda v: v < 3, [1, 2, 5, 1])), list(it.filterfalse(lambda v: v % 2, range(6))), list(it.compress('abcd', [1, 0, 1, 0])), list(it.starmap(pow, [(2, 3), (3, 2)]))))
case('it_group', lambda: ([(k, list(g)) for k, g in it.groupby('aabbbc')], [(k, len(list(g))) for k, g in it.groupby([1, 3, 2, 4, 5], key=lambda v: v % 2)], list(it.zip_longest('ab', [1], fillvalue='-')), list(it.pairwise('abcd')), [list(t) for t in it.tee([1, 2], 2)]))
case('it_batched', lambda: list(it.batched('abcde', 2)))
case('fmt_group_zero', lambda: '{:010,}|{:08,}|{:+012,}|{:015,.2f}'.format(1234, 1234, -1234, 1234.5))
def exit_code():
    try:
        sys.exit(3)
    except SystemExit as e:
        return 'SystemExit', e.args
case('sys_exit', exit_code)
