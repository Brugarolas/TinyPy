"""Generator expressions passed alone to sum, any, all, min, max, list, tuple,
set or sorted run inline in the calling function (compiler.c FusedCallExpr)
while the name still means the builtin; otherwise the call runs as written.
What CPython shows of the generator must not change: the order things are
evaluated in, early exits, which of equal items min/max return, the
`<genexpr>` frame in tracebacks (and its absence for errors of the builtin
itself), a StopIteration raised inside becoming a RuntimeError, and names
rebound before, during or after. Every function runs hot too (CALLS repeats
them). The values are CPython's."""
import builtins


def tb_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
        tb = tb.tb_next
    return out


def sum_squares(xs):
    return sum(x * x for x in xs)


def sum_filtered(xs, k):
    return sum(x + k for x in xs if x % 3)


def sum_nested(m):
    return sum(x * y for row in m for x in row for y in row if y)


def sum_pairs(pairs):
    return sum(a * b for a, b in pairs)


def sum_halves(xs):
    return sum(x * 0.5 for x in xs)


def sum_mixed(xs):
    return sum(x if x % 2 else x * 0.25 for x in xs)


def sum_big(n):
    return sum(x ** 20 for x in range(n))


def sum_empty(xs):
    return sum(x for x in xs if x > 1000)


def sum_inner_comp(m):
    return sum(len([y for y in row if y % 2]) for row in m)


class V:
    def __init__(self, v):
        self.v = v

    def __add__(self, other):
        return V(self.v + (other.v if isinstance(other, V) else other))

    def __radd__(self, other):
        return V(other + self.v)


def sum_objects(n):
    return sum(V(i) for i in range(n)).v


def any_above(xs, t):
    return any(x > t for x in xs)


def all_above(xs, t):
    return all(x > t for x in xs)


def any_count(xs, t):
    log = []
    found = any(log.append(x) or x > t for x in xs)
    return found, len(log)


def all_count(xs, t):
    log = []
    every = all(log.append(x) or x > t for x in xs)
    return every, len(log)


def any_nested(m, t):
    rows = []
    found = any(rows.append(len(row)) or x > t for row in m for x in row)
    return found, len(rows)


def any_truthy(objs):
    return any(o for o in objs), all(o for o in objs)


def min_max(xs):
    return min(x % 7 for x in xs), max(x % 7 for x in xs)


class K:
    def __init__(self, key, tag):
        self.key = key
        self.tag = tag

    def __lt__(self, other):
        return self.key < other.key

    def __gt__(self, other):
        return self.key > other.key


def min_max_ties(n):
    objs = [K(i % 3, i) for i in range(n)]
    return min(o for o in objs).tag, max(o for o in objs).tag


def max_nan():
    nan = float('nan')
    return repr(max(x for x in [1.0, nan, 3.0])), repr(max(x for x in [nan, 1.0, 3.0])), repr(min(x for x in [2.0, nan, 1.0]))


def max_words(words):
    return max(w.upper() for w in words), min(w[::-1] for w in words)


def min_empty(xs):
    try:
        return min(x for x in xs if x < 0)
    except ValueError as e:
        return 'ValueError', str(e), tb_of(e)


def max_type_error():
    try:
        return max(x for x in [1, 'a', 2])
    except TypeError as e:
        return 'TypeError', tb_of(e)  # TinyPy words the message differently


def to_list(xs):
    r = list(x * 2 for x in xs if x)
    return type(r).__name__, r


def to_tuple(xs):
    r = tuple(x % 4 for x in xs)
    return type(r).__name__, r


def to_set(xs):
    r = set(x % 5 for x in xs)
    return type(r).__name__, sorted(r)


def to_sorted(xs):
    return sorted(-x for x in xs), sorted((k % 3, i) for i, k in enumerate(xs))


def to_list_nested(m):
    return list(x + y for row in m for x in row for y in (1, 2)), tuple(x for row in m for x in row if x > 2)


def to_set_unhashable():
    try:
        return set([x] for x in range(3))
    except TypeError as e:
        return 'TypeError', tb_of(e)  # TinyPy words the message differently


def lazy_outer(n):
    log = []

    def source():
        for i in range(n):
            log.append(('make', i))
            yield i

    total = sum(log.append(('use', x)) or x for x in source())
    return total, log


class CountIter:
    def __init__(self, n):
        self.n = n
        self.iters = 0

    def __iter__(self):
        self.iters += 1
        return iter(range(self.n))


def outer_iter_once(n):
    c = CountIter(n)
    return sum(x for x in c), c.iters, list(x for x in c), c.iters


class Rebinder:
    def __iter__(self):
        builtins.sum = lambda it: 'replaced'
        return iter([1, 2, 3])


def rebind_in_outer_iter():
    try:
        # The name was looked up before the outer iterable is evaluated:
        # the builtin runs, as in CPython.
        first = sum(x for x in Rebinder())
        second = sum(x for x in [1, 2, 3])
        return first, second
    finally:
        builtins.sum = BUILTIN_SUM


BUILTIN_SUM = builtins.sum


def rebind_in_element(xs):
    def touch(x):
        builtins.sum = lambda it: 'replaced'
        return x

    try:
        first = sum(touch(x) for x in xs)
        second = sum(x for x in xs)
        return first, second
    finally:
        builtins.sum = BUILTIN_SUM


def my_sum(it):
    return ('mine', [x for x in it])


def shadowed_builtin(xs):
    builtins.sum = my_sum
    try:
        return sum(x * 3 for x in xs)
    finally:
        builtins.sum = BUILTIN_SUM


def local_sum(xs):
    sum = my_sum
    return sum(x + 1 for x in xs)


def default_sum(xs, sum=sum):
    return sum(x + 1 for x in xs)


def closure_any(xs):
    any = lambda it: ('closure', list(it))

    def inner():
        return any(x for x in xs)

    return inner()


def zero_division(xs):
    try:
        return sum(10 // x for x in xs)
    except ZeroDivisionError as e:
        return 'ZeroDivisionError', tb_of(e)


def multiline(xs):
    try:
        return sum(
            10 // x
            for x in xs
            if x != 3)
    except ZeroDivisionError as e:
        return 'ZeroDivisionError', tb_of(e)


class BadNext:
    def __init__(self, n):
        self.i = 0
        self.n = n

    def __iter__(self):
        return self

    def __next__(self):
        self.i += 1
        if self.i == self.n:
            raise KeyError('next %d' % self.i)
        if self.i > self.n + 2:
            raise StopIteration
        return self.i


def outer_next_raises(n):
    try:
        return sum(x for x in BadNext(n))
    except KeyError as e:
        return 'KeyError', tb_of(e)


def outer_iter_raises():
    try:
        return sum(x for x in 5)
    except TypeError as e:
        return 'TypeError', str(e), tb_of(e)


def inner_iter_raises(m):
    try:
        return sum(x for row in m for x in row)
    except TypeError as e:
        return 'TypeError', str(e), tb_of(e)


def add_raises():
    try:
        return sum(x for x in [1, 'a'])
    except TypeError as e:
        return 'TypeError', tb_of(e)  # TinyPy words the message differently


class Falsy:
    def __bool__(self):
        raise ValueError('no truth')


def truth_raises():
    try:
        return any(o for o in [0, Falsy()])
    except ValueError as e:
        return 'ValueError', tb_of(e)


def filter_raises(xs):
    try:
        return list(x for x in xs if 10 // x)
    except ZeroDivisionError as e:
        return 'ZeroDivisionError', tb_of(e)


def stop_in_element(n):
    it = iter(range(3))
    try:
        return sum(next(it) for _ in range(n))
    except RuntimeError as e:
        return type(e).__name__, str(e), type(e.__cause__).__name__, tb_of(e), tb_of(e.__cause__)


def stop_in_filter(n):
    it = iter(range(2))
    try:
        return list(x for x in range(n) if next(it) >= 0)
    except RuntimeError as e:
        return type(e).__name__, str(e)


class StopAdd:
    def __add__(self, other):
        raise StopIteration

    def __radd__(self, other):
        raise StopIteration


def stop_in_add():
    try:
        return sum(x for x in [StopAdd()])
    except StopIteration as e:
        return 'StopIteration', tb_of(e)
    except RuntimeError as e:
        return 'RuntimeError'


def caught_inside(xs):
    out = []
    for x in xs:
        try:
            out.append(max(10 // (y - x) for y in xs))
        except ZeroDivisionError:
            out.append(None)
    return out


def nested_calls(m):
    # The inner generator expression makes this one stay a generator; the
    # inner one runs inline in it.
    return sum(sum(x for x in row) for row in m), max(len(row) for row in m)


def uses_eval(xs):
    k = 100
    return sum(eval('x + 1') for x in xs)


def walrus(xs):
    total = sum((last := x) for x in xs)
    return total, last


def strings(words):
    return sorted(w for w in words if w), list(c for w in words for c in w if c in 'aeiou'), tuple(len(w) for w in words)


def joins(xs, sep):
    return ', '.join(str(x) for x in xs), ''.join(c.upper() for c in 'a1b2c3' if c.isalpha()), sep.join(str(x * 2) for x in xs if x % 2)


class Joiner:
    def join(self, it):
        return ('Joiner', sum(1 for _ in it))


def other_joins(xs):
    return Joiner().join(x for x in xs), Joiner().join(str(x) for x in xs if x)


def join_error(n):
    log = []
    try:
        return ','.join(log.append(x) or (str(x) if x != 2 else x) for x in range(n))
    except TypeError as e:
        # str.join() makes a list of its argument first: every item is made.
        return 'TypeError', str(e), len(log), tb_of(e)


def in_loop(n):
    acc = 0
    for i in range(n):
        acc += sum(j for j in range(i % 7)) + max(j * 3 % 5 for j in range(1, 4)) + any(j > i for j in range(3))
    return acc


# Module level: the loop runs as a function of its own (an outlined loop),
# where comprehensions run inline too.
MODULE_TOTALS = []
for _i in range(40):
    MODULE_TOTALS.append(sum(_x * _i for _x in range(_i)) + max(_x % 5 for _x in range(1, _i + 2)))
MODULE_TB = None
try:
    for _i in range(3):
        MODULE_ERR = sum(10 // (_x - 1) for _x in range(3))
except ZeroDivisionError as _e:
    MODULE_TB = tb_of(_e)

XS = list(range(1, 60))
M = [[(i * j) % 5 for j in range(4)] for i in range(6)]
PAIRS = [(i, i % 4) for i in range(20)]
WORDS = ['alpha', '', 'beta', 'gamma', 'delta', 'epsilon']

ROUND = [
    'sum_squares(XS)', 'sum_filtered(XS, 2)', 'sum_nested(M)', 'sum_pairs(PAIRS)', 'sum_halves(XS)',
    'sum_mixed(XS)', 'sum_big(30)', 'sum_empty(XS)', 'sum_inner_comp(M)', 'sum_objects(20)',
    'any_above(XS, 50)', 'any_above(XS, 100)', 'all_above(XS, 0)', 'all_above(XS, 30)',
    'any_count(XS, 10)', 'all_count(XS, 10)', 'any_nested(M, 3)', 'any_nested(M, 9)',
    'any_truthy([0, None, [], 3])', 'any_truthy([1, 2])', 'any_truthy([])',
    'min_max(XS)', 'min_max_ties(12)', 'max_nan()', 'max_words(WORDS)', 'min_empty(XS)', 'max_type_error()',
    'to_list(range(-3, 4))', 'to_tuple(XS)', 'to_set(XS)', 'to_sorted([5, 3, 9, 1, 3])', 'to_list_nested(M)',
    'to_set_unhashable()', 'lazy_outer(4)', 'outer_iter_once(5)', 'rebind_in_outer_iter()',
    'rebind_in_element([1, 2, 3])', 'shadowed_builtin([1, 2])', 'local_sum([1, 2])', 'default_sum([1, 2])',
    'closure_any([1, 0])', 'zero_division([3, 2, 0, 1])', 'multiline([3, 2, 0, 1])', 'outer_next_raises(3)',
    'outer_iter_raises()', 'inner_iter_raises([[1, 2], 7])', 'add_raises()', 'truth_raises()',
    'filter_raises([2, 5, 20, 1])', 'stop_in_element(5)', 'stop_in_element(2)', 'stop_in_filter(5)',
    'stop_in_add()', 'caught_inside([1, 2, 3])', 'nested_calls(M)', 'uses_eval([1, 2])', 'walrus([4, 5, 6])',
    'strings(WORDS)', 'in_loop(50)', 'joins([1, 2, 3, 4], "/")', 'other_joins([1, 2, 3])', 'join_error(5)', 'MODULE_TOTALS', 'MODULE_TB',
]

# Once cold, then often enough for the functions to be compiled, then again.
CALLS = ROUND + [c for c in ROUND for _ in range(3)] + ['in_loop(3000)'] * 3 + ROUND


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    70210,
    1280,
    230,
    310,
    885.0,
    1117.5,
    343022056203093161541855536399,
    0,
    6,
    190,
    True,
    False,
    True,
    False,
    (True, 11),
    (False, 1),
    (True, 11),
    (False, 24),
    (True, False),
    (True, True),
    (False, True),
    (0, 6),
    (0, 2),
    ('3.0', 'nan', '1.0'),
    ('GAMMA', ''),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 135)]),
    ('TypeError', [('max_type_error', 142)]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('set', [0, 1, 2, 3, 4]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ('TypeError', [('to_set_unhashable', 172)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (6, 'replaced'),
    (6, 'replaced'),
    ('mine', [3, 6]),
    ('mine', [2, 3]),
    5,
    ('closure', [1, 0]),
    ('ZeroDivisionError', [('zero_division', 269), ('<genexpr>', 269)]),
    ('ZeroDivisionError', [('multiline', 276), ('<genexpr>', 277)]),
    ('KeyError', [('outer_next_raises', 303), ('<genexpr>', 303), ('__next__', 295)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 310)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 317), ('<genexpr>', 317)]),
    ('TypeError', [('add_raises', 324)]),
    ('ValueError', [('truth_raises', 336), ('__bool__', 331)]),
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 351)], [('<genexpr>', 351)]),
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 374), ('__radd__', 369)]),
    [None, None, None],
    (30, 4),
    5,
    (15, 6),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    447,
    ('1, 2, 3, 4', 'ABC', '2/6'),
    (('Joiner', 3), ('Joiner', 3)),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 427)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 448), ('<genexpr>', 448)],
    70210,
    70210,
    70210,
    1280,
    1280,
    1280,
    230,
    230,
    230,
    310,
    310,
    310,
    885.0,
    885.0,
    885.0,
    1117.5,
    1117.5,
    1117.5,
    343022056203093161541855536399,
    343022056203093161541855536399,
    343022056203093161541855536399,
    0,
    0,
    0,
    6,
    6,
    6,
    190,
    190,
    190,
    True,
    True,
    True,
    False,
    False,
    False,
    True,
    True,
    True,
    False,
    False,
    False,
    (True, 11),
    (True, 11),
    (True, 11),
    (False, 1),
    (False, 1),
    (False, 1),
    (True, 11),
    (True, 11),
    (True, 11),
    (False, 24),
    (False, 24),
    (False, 24),
    (True, False),
    (True, False),
    (True, False),
    (True, True),
    (True, True),
    (True, True),
    (False, True),
    (False, True),
    (False, True),
    (0, 6),
    (0, 6),
    (0, 6),
    (0, 2),
    (0, 2),
    (0, 2),
    ('3.0', 'nan', '1.0'),
    ('3.0', 'nan', '1.0'),
    ('3.0', 'nan', '1.0'),
    ('GAMMA', ''),
    ('GAMMA', ''),
    ('GAMMA', ''),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 135)]),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 135)]),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 135)]),
    ('TypeError', [('max_type_error', 142)]),
    ('TypeError', [('max_type_error', 142)]),
    ('TypeError', [('max_type_error', 142)]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('set', [0, 1, 2, 3, 4]),
    ('set', [0, 1, 2, 3, 4]),
    ('set', [0, 1, 2, 3, 4]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ('TypeError', [('to_set_unhashable', 172)]),
    ('TypeError', [('to_set_unhashable', 172)]),
    ('TypeError', [('to_set_unhashable', 172)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (6, 'replaced'),
    (6, 'replaced'),
    (6, 'replaced'),
    (6, 'replaced'),
    (6, 'replaced'),
    (6, 'replaced'),
    ('mine', [3, 6]),
    ('mine', [3, 6]),
    ('mine', [3, 6]),
    ('mine', [2, 3]),
    ('mine', [2, 3]),
    ('mine', [2, 3]),
    5,
    5,
    5,
    ('closure', [1, 0]),
    ('closure', [1, 0]),
    ('closure', [1, 0]),
    ('ZeroDivisionError', [('zero_division', 269), ('<genexpr>', 269)]),
    ('ZeroDivisionError', [('zero_division', 269), ('<genexpr>', 269)]),
    ('ZeroDivisionError', [('zero_division', 269), ('<genexpr>', 269)]),
    ('ZeroDivisionError', [('multiline', 276), ('<genexpr>', 277)]),
    ('ZeroDivisionError', [('multiline', 276), ('<genexpr>', 277)]),
    ('ZeroDivisionError', [('multiline', 276), ('<genexpr>', 277)]),
    ('KeyError', [('outer_next_raises', 303), ('<genexpr>', 303), ('__next__', 295)]),
    ('KeyError', [('outer_next_raises', 303), ('<genexpr>', 303), ('__next__', 295)]),
    ('KeyError', [('outer_next_raises', 303), ('<genexpr>', 303), ('__next__', 295)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 310)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 310)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 310)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 317), ('<genexpr>', 317)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 317), ('<genexpr>', 317)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 317), ('<genexpr>', 317)]),
    ('TypeError', [('add_raises', 324)]),
    ('TypeError', [('add_raises', 324)]),
    ('TypeError', [('add_raises', 324)]),
    ('ValueError', [('truth_raises', 336), ('__bool__', 331)]),
    ('ValueError', [('truth_raises', 336), ('__bool__', 331)]),
    ('ValueError', [('truth_raises', 336), ('__bool__', 331)]),
    [2, 5, 1],
    [2, 5, 1],
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 351)], [('<genexpr>', 351)]),
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 351)], [('<genexpr>', 351)]),
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 351)], [('<genexpr>', 351)]),
    1,
    1,
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('RuntimeError', 'generator raised StopIteration'),
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 374), ('__radd__', 369)]),
    ('StopIteration', [('stop_in_add', 374), ('__radd__', 369)]),
    ('StopIteration', [('stop_in_add', 374), ('__radd__', 369)]),
    [None, None, None],
    [None, None, None],
    [None, None, None],
    (30, 4),
    (30, 4),
    (30, 4),
    5,
    5,
    5,
    (15, 6),
    (15, 6),
    (15, 6),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    447,
    447,
    447,
    ('1, 2, 3, 4', 'ABC', '2/6'),
    ('1, 2, 3, 4', 'ABC', '2/6'),
    ('1, 2, 3, 4', 'ABC', '2/6'),
    (('Joiner', 3), ('Joiner', 3)),
    (('Joiner', 3), ('Joiner', 3)),
    (('Joiner', 3), ('Joiner', 3)),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 427)]),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 427)]),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 427)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 448), ('<genexpr>', 448)],
    [('<module>', 448), ('<genexpr>', 448)],
    [('<module>', 448), ('<genexpr>', 448)],
    26986,
    26986,
    26986,
    70210,
    1280,
    230,
    310,
    885.0,
    1117.5,
    343022056203093161541855536399,
    0,
    6,
    190,
    True,
    False,
    True,
    False,
    (True, 11),
    (False, 1),
    (True, 11),
    (False, 24),
    (True, False),
    (True, True),
    (False, True),
    (0, 6),
    (0, 2),
    ('3.0', 'nan', '1.0'),
    ('GAMMA', ''),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 135)]),
    ('TypeError', [('max_type_error', 142)]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('set', [0, 1, 2, 3, 4]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ('TypeError', [('to_set_unhashable', 172)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (6, 'replaced'),
    (6, 'replaced'),
    ('mine', [3, 6]),
    ('mine', [2, 3]),
    5,
    ('closure', [1, 0]),
    ('ZeroDivisionError', [('zero_division', 269), ('<genexpr>', 269)]),
    ('ZeroDivisionError', [('multiline', 276), ('<genexpr>', 277)]),
    ('KeyError', [('outer_next_raises', 303), ('<genexpr>', 303), ('__next__', 295)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 310)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 317), ('<genexpr>', 317)]),
    ('TypeError', [('add_raises', 324)]),
    ('ValueError', [('truth_raises', 336), ('__bool__', 331)]),
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 351)], [('<genexpr>', 351)]),
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 374), ('__radd__', 369)]),
    [None, None, None],
    (30, 4),
    5,
    (15, 6),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    447,
    ('1, 2, 3, 4', 'ABC', '2/6'),
    (('Joiner', 3), ('Joiner', 3)),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 427)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 448), ('<genexpr>', 448)],
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
