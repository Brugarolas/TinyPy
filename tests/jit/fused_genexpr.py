"""Generator expressions passed alone to sum, any, all, min, max, list, tuple,
set or sorted run inline in the calling function (compiler.c FusedCallExpr)
while the name still means the builtin; otherwise the call runs as written.
What CPython shows of the generator must not change: the order things are
evaluated in, early exits, which of equal items min/max return, the
`<genexpr>` frame in tracebacks (and its absence for errors of the builtin
itself), a StopIteration raised inside becoming a RuntimeError, and names
rebound before, during or after. Every function runs hot too (CALLS repeats
them). The parenthesized forms with the arguments these builtins take after
it (sum's start, min/max's key= and default=, sorted's key= and reverse=)
run inline too: those arguments are evaluated after the generator is made,
in their order, in the calling scope. A generator expression inside another
runs inline in it when it reads none of the outer one's targets but in its
first iterable (evaluated where it stands); the outer then runs inline too,
with an entry in tracebacks for each. The values are CPython's."""
import builtins
import gc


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


# The generator expression in parentheses, with more arguments.

def sum_start(xs, k):
    return (sum((x * 2 for x in xs), 10), sum((x for x in xs if x % 3), start=k), sum((x for x in xs), 0.5),
            sum((x for x in xs), -7), sum(([x] for x in xs if x < 4), []), sum((x for x in xs)))


def sum_start_order(xs):
    log = []

    def note(v):
        log.append(v)
        return v

    def source():
        log.append('iter')
        return iter(xs)

    total = sum((note(x) for x in source()), note(100))
    return total, log


def sum_start_scope(xs):
    # The start is evaluated where the call is: `x` there is this x.
    x = 1000
    return sum((x for x in xs), x), x


def sum_start_walrus(xs):
    total = sum((x * x for x in xs), (s := len(xs)))
    return total, s


def sum_start_types(xs):
    out = []
    for start in ['', b'', bytearray(b''), 'abc']:
        try:
            out.append(sum((x for x in xs), start))
        except TypeError as e:
            out.append((str(e), tb_of(e)))
    try:
        out.append(sum((str(x) for x in xs), start=''))
    except TypeError as e:
        out.append(str(e))
    return out


def sum_start_add_error(xs):
    try:
        return sum((x for x in xs), [])
    except TypeError as e:
        return type(e).__name__, tb_of(e)


def sum_start_rebinds(xs):
    # `sum` was looked up before the arguments: rebinding it in one is too late.
    def rebind():
        builtins.sum = lambda it, start: ('mine', start)
        return 5

    try:
        first = sum((x for x in xs), rebind())
        second = sum((x for x in xs), 5)
        return first, second
    finally:
        builtins.sum = BUILTIN_SUM


def keyed(xs):
    return (max((x for x in xs), key=lambda v: -v), min((x for x in xs), key=lambda v: (v % 3, -v)),
            max((x for x in xs), key=None), min((x for x in xs if x > 1000), default='none'),
            max((x for x in xs if x > 1000), key=abs, default=-1), min((x for x in xs), default=-1, key=lambda v: -abs(v)),
            max((x % 4 for x in xs), key=lambda v: v % 2), min((x for x in xs), key=len if False else None))


def keyed_ties(n):
    # Equal keys: the first item wins, for min and for max.
    items = [(i % 3, i) for i in range(n)]
    return (max((p for p in items), key=lambda p: p[0]), min((p for p in items), key=lambda p: p[0]),
            max(((i, -i) for i in range(n)), key=lambda p: p[0] // 4))


def keyed_order(xs):
    log = []

    def note(v):
        log.append(v)
        return v

    def key(v):
        log.append(('key', v))
        return -v

    best = max((note(x) for x in xs), key=note(key), default=note('d'))
    least = min((note(x) for x in xs), default=note('e'), key=note(key))
    return best, least, [entry if isinstance(entry, (int, str, tuple)) else 'function' for entry in log]


def keyed_errors(xs):
    out = []
    try:
        max((x for x in xs), key=1)
    except TypeError as e:
        out.append(('not callable', str(e), tb_of(e)))
    out.append(max((x for x in xs if x > 1000), key=1, default='never called'))
    try:
        min((x for x in xs), key=lambda v: 1 // (v - 3))
    except ZeroDivisionError as e:
        out.append(('key raises', tb_of(e)))
    try:
        max((10 // (x - 2) for x in xs), key=abs)
    except ZeroDivisionError as e:
        out.append(('element raises', tb_of(e)))
    try:
        max((x for x in xs), key=lambda v: 'a' if v % 2 else 1)
    except TypeError as e:
        out.append(('compare', type(e).__name__))
    try:
        min((x for x in xs if x > 1000), key=abs)
    except ValueError as e:
        out.append(('empty', str(e)))
    return out


def keyed_nested(m):
    return (max((x for row in m for x in row), key=lambda v: (v % 3, v)),
            min((x for row in m if row for x in row if x), default=None, key=lambda v: -v))


def sorted_kw(xs):
    return (sorted((x for x in xs), key=lambda v: v % 4), sorted((x for x in xs), reverse=True),
            sorted((x * 3 for x in xs), reverse=True, key=lambda v: v % 5),
            sorted(((x % 3, x) for x in xs), key=lambda p: p[0], reverse=True), sorted((x for x in xs), key=None))


def sorted_kw_errors(xs):
    out = []
    log = []
    try:
        sorted((log.append(x) or x for x in xs), key=lambda v: 1 // (v - 2))
    except ZeroDivisionError as e:
        # sorted() takes every item before it calls the key.
        out.append(('key raises', len(log), tb_of(e)))
    try:
        sorted((x for x in xs), key=7)
    except TypeError as e:
        out.append(('not callable', type(e).__name__))
    return out


def parenthesized(xs, sep):
    return (sum((x for x in xs)), any((x > 3 for x in xs)), all((x > 0 for x in xs)), list((x + 1 for x in xs)),
            tuple((x for x in xs if x % 2)), set((x % 3 for x in xs)), sorted((-x for x in xs)),
            min((x for x in xs)), max((x for x in xs)), sep.join((str(x) for x in xs)))


def extras_with_generators(xs, ys):
    return (max((x for x in xs if x > 1000), default=sum(y for y in ys)),
            sum((x for x in xs), max(y for y in ys)), sorted((x for x in xs), key=lambda v: sum(1 for y in ys if y < v)))


def not_fused_forms(xs):
    # Arguments the builtin does not take this way, or not alone: its own error.
    out = []
    for call in [lambda: max((x for x in xs), 3), lambda: sum((x for x in xs), 1, 2),
                 lambda: sorted((x for x in xs), 1), lambda: list((x for x in xs), 1), lambda: any((x for x in xs), 0),
                 lambda: max((x for x in xs), foo=1), lambda: sum((x for x in xs), 1, start=2),
                 lambda: sorted((x for x in xs), cmp=None), lambda: ''.join((str(x) for x in xs), 1)]:
        try:
            out.append(call())
        except TypeError as e:
            out.append(type(e).__name__)
    kw = {'key': lambda v: -v}
    out.append(max((x for x in xs), **kw))
    args = [10]
    out.append(sum((x for x in xs), *args))
    return out


def extras_released(n):
    # The hidden local holding key= is cleared after the call: a collection
    # then finalizes what only it held. (Whether the default's object is
    # finalized too depends on what dead registers still hold, fused or not.)
    log = []

    class Key:
        def __call__(self, v):
            return -v

        def __del__(self):
            log.append('key')

    class Default:
        def __del__(self):
            log.append('default')

    best = max((x for x in range(n)), key=Key())
    least = min((x for x in range(n)), default=Default())
    gc.collect()
    return best, least, 'key' in log


def extras_in_loop(n):
    acc = 0
    for i in range(n):
        acc += sum((j for j in range(i % 7)), i) + max((j * 3 % 5 for j in range(1, 4)), key=lambda v: -v)
        acc += min((j for j in range(i % 3)), default=i)
    return acc


# Generator expressions inside others.

def nested_sums(m):
    return sum(sum(x for x in row) for row in m), max(min(x for x in row) for row in m)


def nested_any_all(m, t):
    return any(all(x > t for x in row) for row in m), all(any(x == t for x in row) for row in m)


def nested_reads_target(m):
    # The inner one reads `row` beyond its iterable: the outer stays a generator.
    return (any(all(x >= row[0] for x in row) for row in m), sum(sum(x * len(row) for x in row) for row in m),
            sum(sum(x for x in row if x != row[0]) for row in m), sum(sum(x * y for x in row) for row in m for y in range(3)),
            sum(sum(x for x in row for _ in range(y)) for row in m for y in range(3)))


def nested_three(m3):
    return sum(sum(sum(z for z in y) for y in x) for x in m3)


def nested_four(m4):
    return sum(sum(sum(sum(w for w in z) for z in y) for y in x) for x in m4)


def nested_local(m, k):
    return sum(sum(x * k for x in row) for row in m), list(tuple(x + k for x in row if x) for row in m)


def nested_local_rebound(m):
    k = 2
    first = sum(sum(x * k for x in row) for row in m)
    k = 3
    return first, sum(sum(x * k for x in row) for row in m)


def nested_in_iterables(m):
    return (sum(x for x in (y * 2 for y in m[0])), sum(x + y for x in m[0] for y in (z for z in range(x))),
            list(sorted(x for x in row) for row in (r for r in m if r)))


def nested_shadowing(m):
    return sum(sum(x for x in x) for x in m)


def nested_listcomps(m):
    return (sum(len([y for y in row if y > 1]) for row in m), sum(len([sum(z for z in y) for y in row]) for row in m3_of(m)),
            sum(len([sum(z for z in y) + row[0][0] for y in row]) for row in m3_of(m)))


def m3_of(m):
    return [[row, row] for row in m]


def nested_tb_inner(m):
    try:
        return sum(sum(10 // x for x in row) for row in m)
    except ZeroDivisionError as e:
        return tb_of(e)


def nested_tb_inner_consumer(m):
    try:
        return sum(sum(x for x in row) for row in m)
    except TypeError as e:
        return type(e).__name__, tb_of(e)


def nested_tb_outer_consumer(m):
    try:
        return sum(max(x for x in row) for row in m)
    except TypeError as e:
        return type(e).__name__, tb_of(e)


def nested_tb_inner_empty(m):
    try:
        return sum(max(x for x in row) for row in m)
    except ValueError as e:
        return str(e), tb_of(e)


def nested_tb_inner_iter(m):
    try:
        return sum(sum(x for x in row) for row in m)
    except TypeError as e:
        return type(e).__name__, tb_of(e)


def stopper(v):
    if v == 2:
        raise StopIteration
    return v


def nested_stop_inner(m):
    try:
        return sum(sum(stopper(x) for x in row) for row in m)
    except RuntimeError as e:
        return str(e), type(e.__cause__).__name__, tb_of(e), tb_of(e.__cause__)


def nested_stop_inner_key(m):
    try:
        return sum(max((x for x in row), key=stopper) for row in m)
    except RuntimeError as e:
        return str(e), type(e.__cause__).__name__, tb_of(e), tb_of(e.__cause__)


def nested_stop_outer(m):
    try:
        return sum(stopper(sum(x for x in row)) for row in m)
    except RuntimeError as e:
        return str(e), tb_of(e)


BUILTIN_ALL = builtins.all


def nested_rebound_inner(m):
    builtins.all = lambda it: ('mine', list(it))
    try:
        return list(all(x for x in row) for row in m)
    finally:
        builtins.all = BUILTIN_ALL


def nested_reads_target_rebound(m):
    # The same with the inner builtin rebound: its generator runs, reading
    # the outer one's targets.
    builtins.sum = lambda it: ('mine', BUILTIN_SUM(it))
    try:
        return (list(sum(x for x in row if x != row[0]) for row in m), list(sum(x * y for x in row) for row in m for y in range(3)),
                list(sum(x for x in row for _ in range(y)) for row in m for y in range(3)),
                list(sum(x * len(row) for x in row) for row in m))
    finally:
        builtins.sum = BUILTIN_SUM

def nested_rebound_deferred(m):
    # The inner generators are kept, and consumed after the outer one is done.
    saved = []
    builtins.sum = lambda it: saved.append(it) or 0
    try:
        first = list(sum(x * 2 for x in row) for row in m)
    finally:
        builtins.sum = BUILTIN_SUM
    return first, [list(g) for g in saved]


def nested_rebound_midway(m):
    # The inner builtin is rebound by the outer's element, half way.
    count = [0]

    def touch(row):
        count[0] += 1
        if count[0] == 2:
            builtins.all = lambda it: 'mine'
        return row

    try:
        return list(all(x for x in touch(row)) for row in m)
    finally:
        builtins.all = BUILTIN_ALL


def nested_in_loop(n):
    acc = 0
    for i in range(n):
        acc += sum(sum(j for j in range(k)) for k in range(i % 5)) + any(all(j < k for j in range(k)) for k in range(i % 3))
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
    'sum_start(XS, 3)', 'sum_start_order([3, 1, 2])', 'sum_start_scope([1, 2, 3])', 'sum_start_walrus([1, 2, 3])',
    'sum_start_types([1, 2])', 'sum_start_types([])', 'sum_start_add_error([1, 2])', 'sum_start_rebinds([1, 2])',
    'keyed(XS)', 'keyed([-5, 3, -2, 4])', 'keyed_ties(10)', 'keyed_order([3, 1, 2])', 'keyed_order([])',
    'keyed_errors([1, 2, 3, 4])', 'keyed_nested(M)', 'sorted_kw([5, 3, 9, 1, 3, 8])', 'sorted_kw_errors([5, 2, 1])',
    'parenthesized([3, 1, 2], "-")', 'extras_with_generators([1, 2, 3], [4, 5])', 'not_fused_forms([1, 2])',
    'extras_in_loop(50)', 'extras_released(3)',
    'nested_sums(M)', 'nested_any_all(M, 0)', 'nested_any_all(M, 3)', 'nested_reads_target(M)',
    'nested_three([M, M[:2]])', 'nested_four([[M]])', 'nested_local(M, 3)', 'nested_local_rebound(M)',
    'nested_in_iterables(M)', 'nested_shadowing(M)', 'nested_listcomps(M)', 'nested_tb_inner([[1, 2], [3, 0]])',
    'nested_tb_inner_consumer([[1], [2, "a"]])', 'nested_tb_outer_consumer([[1], ["a"]])', 'nested_tb_inner_empty([[1], []])',
    'nested_tb_inner_iter([[1], 5])', 'nested_stop_inner([[1], [3, 2]])', 'nested_stop_inner_key([[1], [3, 2]])',
    'nested_stop_outer([[1], [2]])', 'nested_rebound_inner([[1, 0], [2]])', 'nested_reads_target_rebound(M)', 'nested_rebound_deferred([[1, 2], [3]])',
    'nested_rebound_midway([[1, 0], [2], [0]])', 'nested_in_loop(40)',
]

# Once cold, then often enough for the functions to be compiled, then again.
CALLS = ROUND + [c for c in ROUND for _ in range(3)] + ['in_loop(3000)', 'extras_in_loop(3000)', 'nested_in_loop(3000)'] * 3 + ROUND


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
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 142)]),
    ('TypeError', [('max_type_error', 149)]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('set', [0, 1, 2, 3, 4]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ('TypeError', [('to_set_unhashable', 179)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (6, 'replaced'),
    (6, 'replaced'),
    ('mine', [3, 6]),
    ('mine', [2, 3]),
    5,
    ('closure', [1, 0]),
    ('ZeroDivisionError', [('zero_division', 276), ('<genexpr>', 276)]),
    ('ZeroDivisionError', [('multiline', 283), ('<genexpr>', 284)]),
    ('KeyError', [('outer_next_raises', 310), ('<genexpr>', 310), ('__next__', 302)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 317)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 324), ('<genexpr>', 324)]),
    ('TypeError', [('add_raises', 331)]),
    ('ValueError', [('truth_raises', 343), ('__bool__', 338)]),
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 358)], [('<genexpr>', 358)]),
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 381), ('__radd__', 376)]),
    [None, None, None],
    (30, 4),
    5,
    (15, 6),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    447,
    ('1, 2, 3, 4', 'ABC', '2/6'),
    (('Joiner', 3), ('Joiner', 3)),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 434)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 837), ('<genexpr>', 837)],
    (3550, 1203, 1770.5, 1763, [1, 2, 3], 1770),
    (106, ['iter', 100, 3, 1, 2]),
    (1006, 1000),
    (17, 3),
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    ('TypeError', [('sum_start_add_error', 496)]),
    (8, ('mine', 5)),
    (1, 57, 59, 'none', -1, 59, 1, 1),
    (-5, 3, 4, 'none', -1, -5, 3, -5),
    ((2, 2), (0, 0), (8, -8)),
    (1, 3, ['function', 'd', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2), 'e', 'function', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2)]),
    ('d', 'e', ['function', 'd', 'e', 'function']),
    [('not callable', "'int' object is not callable", [('keyed_errors', 548)]), 'never called', ('key raises', [('keyed_errors', 553), ('<lambda>', 553)]), ('element raises', [('keyed_errors', 557), ('<genexpr>', 557)]), ('compare', 'TypeError'), ('empty', 'min() iterable argument is empty')],
    (2, 4),
    ([8, 5, 9, 1, 3, 3], [9, 8, 5, 3, 3, 1], [9, 9, 24, 3, 27, 15], [(2, 5), (2, 8), (1, 1), (0, 3), (0, 9), (0, 3)], [1, 3, 3, 5, 8, 9]),
    [('key raises', 3, [('sorted_kw_errors', 586), ('<lambda>', 586)]), ('not callable', 'TypeError')],
    (6, False, True, [4, 2, 3], (3, 1), {0, 1, 2}, [-3, -2, -1], 1, 3, '3-1-2'),
    (9, 11, [1, 2, 3]),
    ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 1, 13],
    1928,
    (0, 0, True),
    (30, 0),
    (False, True),
    (False, False),
    (True, 120, 30, 90, 90),
    36,
    30,
    (90, [(), (4, 5, 6), (5, 7, 4), (6, 4, 7), (7, 6, 5), ()]),
    (60, 90),
    (0, 0, [[0, 0, 0, 0], [0, 1, 2, 3], [0, 1, 2, 4], [0, 1, 3, 4], [0, 2, 3, 4], [0, 0, 0, 0]]),
    30,
    (9, 12, 12),
    [('nested_tb_inner', 713), ('<genexpr>', 713), ('<genexpr>', 713)],
    ('TypeError', [('nested_tb_inner_consumer', 720), ('<genexpr>', 720)]),
    ('TypeError', [('nested_tb_outer_consumer', 727)]),
    ('max() iterable argument is empty', [('nested_tb_inner_empty', 734), ('<genexpr>', 734)]),
    ('TypeError', [('nested_tb_inner_iter', 741), ('<genexpr>', 741)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner', 754), ('<genexpr>', 754)], [('<genexpr>', 754), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner_key', 761)], [('<genexpr>', 761), ('stopper', 748)]),
    ('generator raised StopIteration', [('nested_stop_outer', 768)]),
    [('mine', [1, 0]), ('mine', [2])],
    ([('mine', 0), ('mine', 6), ('mine', 7), ('mine', 8), ('mine', 9), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 24), ('mine', 28), ('mine', 32), ('mine', 36), ('mine', 0)]),
    ([0, 0], [[2, 4], [6]]),
    [False, True, 'mine'],
    66,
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
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 142)]),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 142)]),
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 142)]),
    ('TypeError', [('max_type_error', 149)]),
    ('TypeError', [('max_type_error', 149)]),
    ('TypeError', [('max_type_error', 149)]),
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
    ('TypeError', [('to_set_unhashable', 179)]),
    ('TypeError', [('to_set_unhashable', 179)]),
    ('TypeError', [('to_set_unhashable', 179)]),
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
    ('ZeroDivisionError', [('zero_division', 276), ('<genexpr>', 276)]),
    ('ZeroDivisionError', [('zero_division', 276), ('<genexpr>', 276)]),
    ('ZeroDivisionError', [('zero_division', 276), ('<genexpr>', 276)]),
    ('ZeroDivisionError', [('multiline', 283), ('<genexpr>', 284)]),
    ('ZeroDivisionError', [('multiline', 283), ('<genexpr>', 284)]),
    ('ZeroDivisionError', [('multiline', 283), ('<genexpr>', 284)]),
    ('KeyError', [('outer_next_raises', 310), ('<genexpr>', 310), ('__next__', 302)]),
    ('KeyError', [('outer_next_raises', 310), ('<genexpr>', 310), ('__next__', 302)]),
    ('KeyError', [('outer_next_raises', 310), ('<genexpr>', 310), ('__next__', 302)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 317)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 317)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 317)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 324), ('<genexpr>', 324)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 324), ('<genexpr>', 324)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 324), ('<genexpr>', 324)]),
    ('TypeError', [('add_raises', 331)]),
    ('TypeError', [('add_raises', 331)]),
    ('TypeError', [('add_raises', 331)]),
    ('ValueError', [('truth_raises', 343), ('__bool__', 338)]),
    ('ValueError', [('truth_raises', 343), ('__bool__', 338)]),
    ('ValueError', [('truth_raises', 343), ('__bool__', 338)]),
    [2, 5, 1],
    [2, 5, 1],
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 358)], [('<genexpr>', 358)]),
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 358)], [('<genexpr>', 358)]),
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 358)], [('<genexpr>', 358)]),
    1,
    1,
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('RuntimeError', 'generator raised StopIteration'),
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 381), ('__radd__', 376)]),
    ('StopIteration', [('stop_in_add', 381), ('__radd__', 376)]),
    ('StopIteration', [('stop_in_add', 381), ('__radd__', 376)]),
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
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 434)]),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 434)]),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 434)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 837), ('<genexpr>', 837)],
    [('<module>', 837), ('<genexpr>', 837)],
    [('<module>', 837), ('<genexpr>', 837)],
    (3550, 1203, 1770.5, 1763, [1, 2, 3], 1770),
    (3550, 1203, 1770.5, 1763, [1, 2, 3], 1770),
    (3550, 1203, 1770.5, 1763, [1, 2, 3], 1770),
    (106, ['iter', 100, 3, 1, 2]),
    (106, ['iter', 100, 3, 1, 2]),
    (106, ['iter', 100, 3, 1, 2]),
    (1006, 1000),
    (1006, 1000),
    (1006, 1000),
    (17, 3),
    (17, 3),
    (17, 3),
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    ('TypeError', [('sum_start_add_error', 496)]),
    ('TypeError', [('sum_start_add_error', 496)]),
    ('TypeError', [('sum_start_add_error', 496)]),
    (8, ('mine', 5)),
    (8, ('mine', 5)),
    (8, ('mine', 5)),
    (1, 57, 59, 'none', -1, 59, 1, 1),
    (1, 57, 59, 'none', -1, 59, 1, 1),
    (1, 57, 59, 'none', -1, 59, 1, 1),
    (-5, 3, 4, 'none', -1, -5, 3, -5),
    (-5, 3, 4, 'none', -1, -5, 3, -5),
    (-5, 3, 4, 'none', -1, -5, 3, -5),
    ((2, 2), (0, 0), (8, -8)),
    ((2, 2), (0, 0), (8, -8)),
    ((2, 2), (0, 0), (8, -8)),
    (1, 3, ['function', 'd', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2), 'e', 'function', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2)]),
    (1, 3, ['function', 'd', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2), 'e', 'function', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2)]),
    (1, 3, ['function', 'd', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2), 'e', 'function', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2)]),
    ('d', 'e', ['function', 'd', 'e', 'function']),
    ('d', 'e', ['function', 'd', 'e', 'function']),
    ('d', 'e', ['function', 'd', 'e', 'function']),
    [('not callable', "'int' object is not callable", [('keyed_errors', 548)]), 'never called', ('key raises', [('keyed_errors', 553), ('<lambda>', 553)]), ('element raises', [('keyed_errors', 557), ('<genexpr>', 557)]), ('compare', 'TypeError'), ('empty', 'min() iterable argument is empty')],
    [('not callable', "'int' object is not callable", [('keyed_errors', 548)]), 'never called', ('key raises', [('keyed_errors', 553), ('<lambda>', 553)]), ('element raises', [('keyed_errors', 557), ('<genexpr>', 557)]), ('compare', 'TypeError'), ('empty', 'min() iterable argument is empty')],
    [('not callable', "'int' object is not callable", [('keyed_errors', 548)]), 'never called', ('key raises', [('keyed_errors', 553), ('<lambda>', 553)]), ('element raises', [('keyed_errors', 557), ('<genexpr>', 557)]), ('compare', 'TypeError'), ('empty', 'min() iterable argument is empty')],
    (2, 4),
    (2, 4),
    (2, 4),
    ([8, 5, 9, 1, 3, 3], [9, 8, 5, 3, 3, 1], [9, 9, 24, 3, 27, 15], [(2, 5), (2, 8), (1, 1), (0, 3), (0, 9), (0, 3)], [1, 3, 3, 5, 8, 9]),
    ([8, 5, 9, 1, 3, 3], [9, 8, 5, 3, 3, 1], [9, 9, 24, 3, 27, 15], [(2, 5), (2, 8), (1, 1), (0, 3), (0, 9), (0, 3)], [1, 3, 3, 5, 8, 9]),
    ([8, 5, 9, 1, 3, 3], [9, 8, 5, 3, 3, 1], [9, 9, 24, 3, 27, 15], [(2, 5), (2, 8), (1, 1), (0, 3), (0, 9), (0, 3)], [1, 3, 3, 5, 8, 9]),
    [('key raises', 3, [('sorted_kw_errors', 586), ('<lambda>', 586)]), ('not callable', 'TypeError')],
    [('key raises', 3, [('sorted_kw_errors', 586), ('<lambda>', 586)]), ('not callable', 'TypeError')],
    [('key raises', 3, [('sorted_kw_errors', 586), ('<lambda>', 586)]), ('not callable', 'TypeError')],
    (6, False, True, [4, 2, 3], (3, 1), {0, 1, 2}, [-3, -2, -1], 1, 3, '3-1-2'),
    (6, False, True, [4, 2, 3], (3, 1), {0, 1, 2}, [-3, -2, -1], 1, 3, '3-1-2'),
    (6, False, True, [4, 2, 3], (3, 1), {0, 1, 2}, [-3, -2, -1], 1, 3, '3-1-2'),
    (9, 11, [1, 2, 3]),
    (9, 11, [1, 2, 3]),
    (9, 11, [1, 2, 3]),
    ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 1, 13],
    ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 1, 13],
    ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 1, 13],
    1928,
    1928,
    1928,
    (0, 0, True),
    (0, 0, True),
    (0, 0, True),
    (30, 0),
    (30, 0),
    (30, 0),
    (False, True),
    (False, True),
    (False, True),
    (False, False),
    (False, False),
    (False, False),
    (True, 120, 30, 90, 90),
    (True, 120, 30, 90, 90),
    (True, 120, 30, 90, 90),
    36,
    36,
    36,
    30,
    30,
    30,
    (90, [(), (4, 5, 6), (5, 7, 4), (6, 4, 7), (7, 6, 5), ()]),
    (90, [(), (4, 5, 6), (5, 7, 4), (6, 4, 7), (7, 6, 5), ()]),
    (90, [(), (4, 5, 6), (5, 7, 4), (6, 4, 7), (7, 6, 5), ()]),
    (60, 90),
    (60, 90),
    (60, 90),
    (0, 0, [[0, 0, 0, 0], [0, 1, 2, 3], [0, 1, 2, 4], [0, 1, 3, 4], [0, 2, 3, 4], [0, 0, 0, 0]]),
    (0, 0, [[0, 0, 0, 0], [0, 1, 2, 3], [0, 1, 2, 4], [0, 1, 3, 4], [0, 2, 3, 4], [0, 0, 0, 0]]),
    (0, 0, [[0, 0, 0, 0], [0, 1, 2, 3], [0, 1, 2, 4], [0, 1, 3, 4], [0, 2, 3, 4], [0, 0, 0, 0]]),
    30,
    30,
    30,
    (9, 12, 12),
    (9, 12, 12),
    (9, 12, 12),
    [('nested_tb_inner', 713), ('<genexpr>', 713), ('<genexpr>', 713)],
    [('nested_tb_inner', 713), ('<genexpr>', 713), ('<genexpr>', 713)],
    [('nested_tb_inner', 713), ('<genexpr>', 713), ('<genexpr>', 713)],
    ('TypeError', [('nested_tb_inner_consumer', 720), ('<genexpr>', 720)]),
    ('TypeError', [('nested_tb_inner_consumer', 720), ('<genexpr>', 720)]),
    ('TypeError', [('nested_tb_inner_consumer', 720), ('<genexpr>', 720)]),
    ('TypeError', [('nested_tb_outer_consumer', 727)]),
    ('TypeError', [('nested_tb_outer_consumer', 727)]),
    ('TypeError', [('nested_tb_outer_consumer', 727)]),
    ('max() iterable argument is empty', [('nested_tb_inner_empty', 734), ('<genexpr>', 734)]),
    ('max() iterable argument is empty', [('nested_tb_inner_empty', 734), ('<genexpr>', 734)]),
    ('max() iterable argument is empty', [('nested_tb_inner_empty', 734), ('<genexpr>', 734)]),
    ('TypeError', [('nested_tb_inner_iter', 741), ('<genexpr>', 741)]),
    ('TypeError', [('nested_tb_inner_iter', 741), ('<genexpr>', 741)]),
    ('TypeError', [('nested_tb_inner_iter', 741), ('<genexpr>', 741)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner', 754), ('<genexpr>', 754)], [('<genexpr>', 754), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner', 754), ('<genexpr>', 754)], [('<genexpr>', 754), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner', 754), ('<genexpr>', 754)], [('<genexpr>', 754), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner_key', 761)], [('<genexpr>', 761), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner_key', 761)], [('<genexpr>', 761), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner_key', 761)], [('<genexpr>', 761), ('stopper', 748)]),
    ('generator raised StopIteration', [('nested_stop_outer', 768)]),
    ('generator raised StopIteration', [('nested_stop_outer', 768)]),
    ('generator raised StopIteration', [('nested_stop_outer', 768)]),
    [('mine', [1, 0]), ('mine', [2])],
    [('mine', [1, 0]), ('mine', [2])],
    [('mine', [1, 0]), ('mine', [2])],
    ([('mine', 0), ('mine', 6), ('mine', 7), ('mine', 8), ('mine', 9), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 24), ('mine', 28), ('mine', 32), ('mine', 36), ('mine', 0)]),
    ([('mine', 0), ('mine', 6), ('mine', 7), ('mine', 8), ('mine', 9), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 24), ('mine', 28), ('mine', 32), ('mine', 36), ('mine', 0)]),
    ([('mine', 0), ('mine', 6), ('mine', 7), ('mine', 8), ('mine', 9), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 24), ('mine', 28), ('mine', 32), ('mine', 36), ('mine', 0)]),
    ([0, 0], [[2, 4], [6]]),
    ([0, 0], [[2, 4], [6]]),
    ([0, 0], [[2, 4], [6]]),
    [False, True, 'mine'],
    [False, True, 'mine'],
    [False, True, 'mine'],
    66,
    66,
    66,
    26986,
    6014984,
    5000,
    26986,
    6014984,
    5000,
    26986,
    6014984,
    5000,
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
    ('ValueError', 'min() iterable argument is empty', [('min_empty', 142)]),
    ('TypeError', [('max_type_error', 149)]),
    ('list', [-6, -4, -2, 2, 4, 6]),
    ('tuple', (1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3)),
    ('set', [0, 1, 2, 3, 4]),
    ([-9, -5, -3, -3, -1], [(0, 1), (0, 2), (0, 4), (1, 3), (2, 0)]),
    ([1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 2, 3, 3, 4, 4, 5, 1, 2, 3, 4, 5, 6, 2, 3, 1, 2, 4, 5, 2, 3, 5, 6, 1, 2, 5, 6, 4, 5, 3, 4, 1, 2, 1, 2, 1, 2, 1, 2], (3, 4, 3, 4, 4, 3)),
    ('TypeError', [('to_set_unhashable', 179)]),
    (6, [('make', 0), ('use', 0), ('make', 1), ('use', 1), ('make', 2), ('use', 2), ('make', 3), ('use', 3)]),
    (10, 1, [0, 1, 2, 3, 4], 2),
    (6, 'replaced'),
    (6, 'replaced'),
    ('mine', [3, 6]),
    ('mine', [2, 3]),
    5,
    ('closure', [1, 0]),
    ('ZeroDivisionError', [('zero_division', 276), ('<genexpr>', 276)]),
    ('ZeroDivisionError', [('multiline', 283), ('<genexpr>', 284)]),
    ('KeyError', [('outer_next_raises', 310), ('<genexpr>', 310), ('__next__', 302)]),
    ('TypeError', "'int' object is not iterable", [('outer_iter_raises', 317)]),
    ('TypeError', "'int' object is not iterable", [('inner_iter_raises', 324), ('<genexpr>', 324)]),
    ('TypeError', [('add_raises', 331)]),
    ('ValueError', [('truth_raises', 343), ('__bool__', 338)]),
    [2, 5, 1],
    ('RuntimeError', 'generator raised StopIteration', 'StopIteration', [('stop_in_element', 358)], [('<genexpr>', 358)]),
    1,
    ('RuntimeError', 'generator raised StopIteration'),
    ('StopIteration', [('stop_in_add', 381), ('__radd__', 376)]),
    [None, None, None],
    (30, 4),
    5,
    (15, 6),
    (['alpha', 'beta', 'delta', 'epsilon', 'gamma'], ['a', 'a', 'e', 'a', 'a', 'a', 'e', 'a', 'e', 'i', 'o'], (5, 0, 4, 5, 5, 7)),
    447,
    ('1, 2, 3, 4', 'ABC', '2/6'),
    (('Joiner', 3), ('Joiner', 3)),
    ('TypeError', 'sequence item 2: expected str instance, int found', 5, [('join_error', 434)]),
    [1, 2, 5, 13, 28, 54, 94, 151, 228, 328, 454, 609, 796, 1018, 1278, 1579, 1924, 2316, 2758, 3253, 3804, 4414, 5086, 5823, 6628, 7504, 8454, 9481, 10588, 11778, 13054, 14419, 15876, 17428, 19078, 20829, 22684, 24646, 26718, 28903],
    [('<module>', 837), ('<genexpr>', 837)],
    (3550, 1203, 1770.5, 1763, [1, 2, 3], 1770),
    (106, ['iter', 100, 3, 1, 2]),
    (1006, 1000),
    (17, 3),
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    [("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytes [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum bytearray [use b''.join(seq) instead]", [('sum_start_types', 484)]), ("sum() can't sum strings [use ''.join(seq) instead]", [('sum_start_types', 484)]), "sum() can't sum strings [use ''.join(seq) instead]"],
    ('TypeError', [('sum_start_add_error', 496)]),
    (8, ('mine', 5)),
    (1, 57, 59, 'none', -1, 59, 1, 1),
    (-5, 3, 4, 'none', -1, -5, 3, -5),
    ((2, 2), (0, 0), (8, -8)),
    (1, 3, ['function', 'd', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2), 'e', 'function', 3, ('key', 3), 1, ('key', 1), 2, ('key', 2)]),
    ('d', 'e', ['function', 'd', 'e', 'function']),
    [('not callable', "'int' object is not callable", [('keyed_errors', 548)]), 'never called', ('key raises', [('keyed_errors', 553), ('<lambda>', 553)]), ('element raises', [('keyed_errors', 557), ('<genexpr>', 557)]), ('compare', 'TypeError'), ('empty', 'min() iterable argument is empty')],
    (2, 4),
    ([8, 5, 9, 1, 3, 3], [9, 8, 5, 3, 3, 1], [9, 9, 24, 3, 27, 15], [(2, 5), (2, 8), (1, 1), (0, 3), (0, 9), (0, 3)], [1, 3, 3, 5, 8, 9]),
    [('key raises', 3, [('sorted_kw_errors', 586), ('<lambda>', 586)]), ('not callable', 'TypeError')],
    (6, False, True, [4, 2, 3], (3, 1), {0, 1, 2}, [-3, -2, -1], 1, 3, '3-1-2'),
    (9, 11, [1, 2, 3]),
    ['TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 'TypeError', 1, 13],
    1928,
    (0, 0, True),
    (30, 0),
    (False, True),
    (False, False),
    (True, 120, 30, 90, 90),
    36,
    30,
    (90, [(), (4, 5, 6), (5, 7, 4), (6, 4, 7), (7, 6, 5), ()]),
    (60, 90),
    (0, 0, [[0, 0, 0, 0], [0, 1, 2, 3], [0, 1, 2, 4], [0, 1, 3, 4], [0, 2, 3, 4], [0, 0, 0, 0]]),
    30,
    (9, 12, 12),
    [('nested_tb_inner', 713), ('<genexpr>', 713), ('<genexpr>', 713)],
    ('TypeError', [('nested_tb_inner_consumer', 720), ('<genexpr>', 720)]),
    ('TypeError', [('nested_tb_outer_consumer', 727)]),
    ('max() iterable argument is empty', [('nested_tb_inner_empty', 734), ('<genexpr>', 734)]),
    ('TypeError', [('nested_tb_inner_iter', 741), ('<genexpr>', 741)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner', 754), ('<genexpr>', 754)], [('<genexpr>', 754), ('stopper', 748)]),
    ('generator raised StopIteration', 'StopIteration', [('nested_stop_inner_key', 761)], [('<genexpr>', 761), ('stopper', 748)]),
    ('generator raised StopIteration', [('nested_stop_outer', 768)]),
    [('mine', [1, 0]), ('mine', [2])],
    ([('mine', 0), ('mine', 6), ('mine', 7), ('mine', 8), ('mine', 9), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 0), ('mine', 0), ('mine', 0), ('mine', 6), ('mine', 12), ('mine', 0), ('mine', 7), ('mine', 14), ('mine', 0), ('mine', 8), ('mine', 16), ('mine', 0), ('mine', 9), ('mine', 18), ('mine', 0), ('mine', 0), ('mine', 0)], [('mine', 0), ('mine', 24), ('mine', 28), ('mine', 32), ('mine', 36), ('mine', 0)]),
    ([0, 0], [[2, 4], [6]]),
    [False, True, 'mine'],
    66,
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
