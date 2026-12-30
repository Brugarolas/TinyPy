"""Hot loops in functions with handlers (compiled since the JIT models the
implicit edge from every instruction under a try to its handler): a loop
inside a try, or before or after one, whose body has no try of its own. An
exception raised in native code leaves the frame as the interpreter has it at
that instruction, and the handler runs interpreted: what it reads (a local
the loop wrote, an object, a list item, a field) must be the value of the trip
that raised. Every function is called hot first, then with an input that
raises on some trip; the values are CPython's."""
import gc
import sys


def tb_of(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
        tb = tb.tb_next
    return out


class Box:
    def __init__(self, v):
        self.v = v


class Pair:
    def __init__(self, v, w):
        self.v = v
        self.w = w


class Other:
    pass


# The example: `last` is read only by the handler.
def last_int(xs):
    last = None
    try:
        for x in xs:
            last = x
            y = 100 // x
    except ZeroDivisionError:
        return 'caught', last
    return 'done', y


def last_float(xs):
    acc = 0.0
    last = -1.0
    try:
        for x in xs:
            last = x * 0.5
            acc += 1.0 / x
    except ZeroDivisionError:
        return 'caught', last, acc
    return 'done', last, acc


def range_acc(n, d):
    total = 0
    k = -1
    try:
        for i in range(n):
            total += i * 3
            k = i
            total += 1000 // (i - d)
    except ZeroDivisionError:
        return 'caught', total, k
    return 'done', total, k


def last_obj(xs):
    b = None
    try:
        for x in xs:
            b = Box(x)
            b.v = b.v * 2 + 1
            y = 7 // x
    except ZeroDivisionError:
        return 'caught', b.v
    return 'done', b.v


def last_list(xs, out):
    i = -1
    try:
        for i in range(len(xs)):
            out[i & 3] = xs[i] * 2
            y = 10 // xs[i]
    except ZeroDivisionError:
        return 'caught', i, out[:]
    return 'done', i, out[:]


def last_field(xs, p):
    try:
        for x in xs:
            p.v = x + 1
            p.w = p.v * 3
            y = 10 // x
    except ZeroDivisionError:
        return 'caught', p.v, p.w
    return 'done', p.v, p.w


# A local an inner range loop writes on every trip before reading it, read
# after that loop: written to the frame only when the loop ends (a late
# local), unless what the handler reads makes it live in the loop's body.
def late_last(rows):
    last = -1
    total = 0
    try:
        for row in rows:
            for j in range(len(row)):
                y = 100 // row[j]
                last = j
            total += last
    except ZeroDivisionError:
        return 'caught', last, total
    return 'done', last, total


def late_float(rows):
    last = -1.0
    total = 0.0
    try:
        for row in rows:
            for j in range(len(row)):
                y = 1.0 / row[j]
                last = y * 2.0
            total += last
    except ZeroDivisionError:
        return 'caught', last, total
    return 'done', last, total


# Raised by an index, a key, an attribute, a call, next().
def by_index(xs, n):
    s = 0
    i = -1
    try:
        for i in range(n):
            s += xs[i]
    except IndexError:
        return 'caught', s, i
    return 'done', s, i


def by_key(d, keys):
    s = 0
    try:
        for k in keys:
            s += d[k]
    except KeyError as e:
        return 'caught', s, e.args[0]
    return 'done', s


def by_attr(objs):
    s = 0
    try:
        for o in objs:
            s += o.v
    except AttributeError:
        return 'caught', s
    return 'done', s


def check(x):
    if x == 777:
        raise ValueError('bad %d' % x)
    return x + 1


def by_call(n):
    s = 0
    try:
        for i in range(n):
            s += check(i)
    except ValueError as e:
        return 'caught', s, str(e), tb_of(e)
    return 'done', s


def inv(x):
    return 1.0 / x


def by_inlined(xs):
    s = 0.0
    try:
        for x in xs:
            s += inv(x)
    except ZeroDivisionError as e:
        return 'caught', s, tb_of(e)
    return 'done', s


def by_next(it, n):
    s = 0
    i = -1
    try:
        for i in range(n):
            s += next(it)
    except StopIteration:
        return 'caught', s, i
    return 'done', s, i


# A function that is no candidate for inlining (it calls itself): called
# through its frameless body, which must leave a frame for the traceback
# (no more than 7 of them: TinyPy keeps the innermost 7 entries).
def walk(n, bad):
    if n == bad:
        raise KeyError(n)
    if n <= 0:
        return 0
    return 1 + walk(n - 1, bad)


def by_fast(n, bad):
    s = 0
    i = -1
    try:
        for i in range(n):
            s += walk(4, bad if i == n - 3 else -1)
    except KeyError as e:
        return 'caught', s, i, tb_of(e)
    return 'done', s, i


# A finalizer that raises: never seen by the handler (an unraisable error,
# reported once).
DEL_RAISED = []


class Noisy:
    def __del__(self):
        if not DEL_RAISED:
            DEL_RAISED.append(1)
            raise RuntimeError('in __del__')


def by_del(n):
    s = 0
    try:
        for i in range(n):
            o = Noisy()
            s += i
            if i % 100 == 0:
                gc.collect()
    except RuntimeError:
        return 'caught', s
    return 'done', s


# The exception on the first trip, on the last, and just after the loop is
# compiled (each in code of its own, entered for the first time).
def first_trip(xs):
    last = None
    try:
        for x in xs:
            last = x
            y = 100 // x
    except ZeroDivisionError:
        return 'caught', last
    return 'done', y


def fresh_a(xs):
    k = 0
    last = None
    try:
        for x in xs:
            last = x
            k += 1
            y = 100 // x
    except ZeroDivisionError:
        return 'caught', last, k
    return 'done', y, k


def fresh_b(xs):
    k = 0
    last = None
    try:
        for x in xs:
            last = x
            k += 1
            y = 100 // x
    except ZeroDivisionError:
        return 'caught', last, k
    return 'done', y, k


def fresh_c(xs):
    k = 0
    last = None
    try:
        for x in xs:
            last = x
            k += 1
            y = 100 // x
    except ZeroDivisionError:
        return 'caught', last, k
    return 'done', y, k


def fresh_d(n, d):
    total = 0
    try:
        for i in range(n):
            total += 100 // (d - i)
    except ZeroDivisionError:
        return 'caught', total, i
    return 'done', total, i


# Nested tries, else, finally, raise ... from, an exception in a handler, a
# bare raise, sys.exc_info(); the loops are under them, or in a handler.
def nested(xs, log):
    total = 0
    try:
        try:
            for x in xs:
                total += 10 // x
        except ZeroDivisionError:
            log.append('inner')
            raise KeyError('k') from None
        else:
            log.append('else')
        finally:
            log.append('finally %d' % total)
    except KeyError as e:
        log.append('outer %r %r' % (e.__cause__, e.__suppress_context__))
        return total, log, sys.exc_info()[0].__name__
    return total, log, sys.exc_info()[0]


def loop_in_handler(xs):
    s = -1
    try:
        try:
            raise ValueError('first')
        except ValueError:
            s = 0
            for x in xs:
                s += 10 // x
            return 'done', s, sys.exc_info()[0].__name__
    except ZeroDivisionError as e:
        return 'caught', s, type(e.__context__).__name__, sys.exc_info()[0].__name__


def reraise(xs):
    try:
        try:
            for x in xs:
                y = 5 // x
        except ZeroDivisionError:
            raise
    except ZeroDivisionError as e:
        return 'reraised', tb_of(e)
    return 'done', y


def info_in_loop(n):
    try:
        raise KeyError('a')
    except KeyError:
        names = []
        for i in range(n):
            names.append(sys.exc_info()[0].__name__)
        return names[:2], len(names)


def loop_in_finally(n, fail):
    s = 0
    log = []
    try:
        if fail:
            raise ValueError('f')
    except ValueError:
        log.append('except')
    finally:
        for i in range(n):
            s += i & 7
        log.append('finally')
    return s, log


def early_return(xs, stop):
    try:
        for x in xs:
            if x == stop:
                return 'early', x
    finally:
        xs.append(-1)
    return 'end', len(xs)


def return_in_handler(xs):
    try:
        y = 1 // 0
    except ZeroDivisionError:
        for x in xs:
            if x == 50:
                return 'from handler', x
    return 'none'


def clean():
    return sys.exc_info()


# A small callee with a handler of its own, called from hot loops (never run
# in its caller's frame: inlined, spliced or frameless, it would have no
# exception entries).
def safe_div(a, b):
    try:
        return a // b
    except ZeroDivisionError:
        return -1


def calls_safe(xs):
    s = 0
    for x in xs:
        s += safe_div(100, x)
    return s


def calls_safe_in_try(xs):
    s = 0
    try:
        for x in xs:
            s += safe_div(100, x) + 1000 // (x + 1)
    except ZeroDivisionError:
        return 'caught', s
    return 'done', s


# An int that leaves int64 inside the try: the rest of the loop in bigints.
def overflow(n):
    total = 1
    try:
        for i in range(n):
            total = total * 3 + i
    except ZeroDivisionError:
        return -1
    return total % 1000000007, total.bit_length()


def overflow_add(n):
    total = 0
    try:
        for i in range(n):
            total += (1 << 61) + i
    except OverflowError:
        return -1
    return total, total.bit_length()


# A loop after the try, which the handler skips into.
def after_try(xs, n):
    s = 0
    try:
        s = 100 // xs[0]
    except ZeroDivisionError:
        s = -5
    for i in range(n):
        s += i % 3
    return s


ROWS = [[1 + (k + j) % 7 for j in range(50)] for k in range(100)]
ROWS_ZERO = [list(r) for r in ROWS]
ROWS_ZERO[60][30] = 0
FROWS = [[float(1 + (k + j) % 7) for j in range(50)] for k in range(100)]
FROWS_ZERO = [list(r) for r in FROWS]
FROWS_ZERO[70][20] = 0.0
XS_OK = list(range(1, 2000))
XS_MID = list(range(1, 1000)) + [0] + list(range(1, 1000))
XS_LAST = list(range(1, 2000)) + [0]
XS_FIRST = [0] + list(range(1, 2000))
FL_OK = [float(i) for i in range(1, 3000)]
FL_MID = [float(i) for i in range(1, 1500)] + [0.0] + [float(i) for i in range(1, 1500)]
D = {k: k * 2 for k in range(1000)}
BOXES = [Box(i) for i in range(1500)]
BOXES_OTHER = BOXES[:800] + [Other()] + BOXES[800:]

CALLS = [
    'last_int(XS_OK)', 'last_int(XS_OK)', 'last_int(XS_MID)', 'last_int(XS_LAST)', 'last_int(XS_FIRST)',
    'last_int(XS_OK)', 'last_int(XS_MID)',
    'last_float(FL_OK)', 'last_float(FL_OK)', 'last_float(FL_MID)', 'last_float(FL_OK)', 'last_float(FL_MID)',
    'range_acc(3000, -1)', 'range_acc(3000, -1)', 'range_acc(3000, 1500)', 'range_acc(3000, 0)',
    'range_acc(3000, 2999)', 'range_acc(3000, -1)', 'range_acc(3000, 20)',
    'last_obj(XS_OK)', 'last_obj(XS_OK)', 'last_obj(XS_MID)', 'last_obj(XS_LAST)',
    'last_list(XS_OK, [0, 0, 0, 0])', 'last_list(XS_OK, [0, 0, 0, 0])', 'last_list(XS_MID, [0, 0, 0, 0])',
    'last_list(XS_FIRST, [9, 9, 9, 9])',
    'last_field(XS_OK, Pair(0, 0))', 'last_field(XS_OK, Pair(0, 0))', 'last_field(XS_MID, Pair(0, 0))',
    'last_field(XS_LAST, Pair(0, 0))',
    'late_last(ROWS)', 'late_last(ROWS)', 'late_last(ROWS_ZERO)', 'late_last(ROWS)', 'late_last(ROWS_ZERO)',
    'late_float(FROWS)', 'late_float(FROWS)', 'late_float(FROWS_ZERO)', 'late_float(FROWS_ZERO)',
    'by_index(XS_OK, len(XS_OK))', 'by_index(XS_OK, len(XS_OK))', 'by_index(XS_OK, len(XS_OK) + 5)',
    'by_index(XS_OK, len(XS_OK))', 'by_index(XS_OK, len(XS_OK) + 1)',
    'by_key(D, list(range(1000)))', 'by_key(D, list(range(1000)))', 'by_key(D, list(range(500)) + [-3] + [1])',
    'by_attr(BOXES)', 'by_attr(BOXES)', 'by_attr(BOXES_OTHER)', 'by_attr(BOXES)',
    'by_call(700)', 'by_call(700)', 'by_call(2000)', 'by_call(700)',
    'by_inlined(FL_OK)', 'by_inlined(FL_OK)', 'by_inlined(FL_MID)',
    'by_next(iter(range(5000)), 2000)', 'by_next(iter(range(5000)), 2000)', 'by_next(iter(range(500)), 2000)',
    'by_fast(300, 3)', 'by_fast(300, -1)', 'by_fast(300, 3)', 'by_fast(400, 0)',
    'by_del(300)', 'len(DEL_RAISED)',
    'first_trip(XS_OK)', 'first_trip(XS_OK)', 'first_trip(XS_FIRST)',
    'fresh_a([1] * 10 + [0] + [1] * 50)', 'fresh_b([1] * 11 + [0] + [1] * 50)', 'fresh_c([1] * 12 + [0] + [1] * 50)',
    'fresh_d(100, 13)',
    'nested(XS_OK, [])', 'nested(XS_OK, [])', 'nested(XS_MID, [])', 'clean()',
    'loop_in_handler(XS_OK)', 'loop_in_handler(XS_OK)', 'loop_in_handler(XS_MID)', 'clean()',
    'reraise(XS_OK)', 'reraise(XS_OK)', 'reraise(XS_MID)', 'clean()',
    'info_in_loop(2000)', 'info_in_loop(2000)', 'clean()',
    'loop_in_finally(3000, False)', 'loop_in_finally(3000, True)', 'loop_in_finally(3000, False)',
    'early_return(list(range(2000)), 1500)', 'early_return(list(range(2000)), 1500)',
    'early_return(list(range(2000)), -9)', 'clean()',
    'return_in_handler(list(range(100)))', 'return_in_handler(list(range(100)))', 'clean()',
    'calls_safe(XS_OK)', 'calls_safe(XS_OK)', 'calls_safe(XS_MID)', 'calls_safe(XS_MID)',
    'calls_safe_in_try(XS_OK)', 'calls_safe_in_try(XS_MID)', 'calls_safe_in_try(XS_MID + [-1])',
    'overflow(30)', 'overflow(30)', 'overflow(200)', 'overflow(200)',
    'overflow_add(3000)', 'overflow_add(3000)',
    'after_try([1], 3000)', 'after_try([0], 3000)', 'after_try([1], 3000)',
]


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    ('done', 0),
    ('done', 0),
    ('caught', 0),
    ('caught', 0),
    ('caught', 0),
    ('done', 0),
    ('caught', 0),
    ('done', 1499.5, 8.583416556625835),
    ('done', 1499.5, 8.583416556625835),
    ('caught', 0.0, 7.890102681621464),
    ('done', 1499.5, 8.583416556625835),
    ('caught', 0.0, 7.890102681621464),
    ('done', 13502569, 2999),
    ('done', 13502569, 2999),
    ('caught', 3368697, 1500),
    ('caught', 0, 0),
    ('caught', 13485448, 2999),
    ('done', 13502569, 2999),
    ('caught', -2973, 20),
    ('done', 3999),
    ('done', 3999),
    ('caught', 1),
    ('caught', 1),
    ('done', 1998, [3994, 3996, 3998, 3992]),
    ('done', 1998, [3994, 3996, 3998, 3992]),
    ('caught', 999, [1994, 1996, 1998, 0]),
    ('caught', 0, [0, 9, 9, 9]),
    ('done', 2000, 6000),
    ('done', 2000, 6000),
    ('caught', 1, 3),
    ('caught', 1, 3),
    ('done', 49, 4900),
    ('done', 49, 4900),
    ('caught', 29, 2940),
    ('done', 49, 4900),
    ('caught', 29, 2940),
    ('done', 1.0, 75.6),
    ('done', 1.0, 75.6),
    ('caught', 0.3333333333333333, 51.85714285714284),
    ('caught', 0.3333333333333333, 51.85714285714284),
    ('done', 1999000, 1998),
    ('done', 1999000, 1998),
    ('caught', 1999000, 1999),
    ('done', 1999000, 1998),
    ('caught', 1999000, 1999),
    ('done', 999000),
    ('done', 999000),
    ('caught', 249500, -3),
    ('done', 1124250),
    ('done', 1124250),
    ('caught', 319600),
    ('done', 1124250),
    ('done', 245350),
    ('done', 245350),
    ('caught', 302253, 'bad 777', [('by_call', 181), ('check', 173)]),
    ('done', 245350),
    ('done', 8.583416556625835),
    ('done', 8.583416556625835),
    ('caught', 7.890102681621464, [('by_inlined', 195), ('inv', 188)]),
    ('done', 1999000, 1999),
    ('done', 1999000, 1999),
    ('caught', 124750, 500),
    ('caught', 1188, 297, [('by_fast', 228), ('walk', 220), ('walk', 217)]),
    ('done', 1200, 299),
    ('caught', 1188, 297, [('by_fast', 228), ('walk', 220), ('walk', 217)]),
    ('caught', 1588, 397, [('by_fast', 228), ('walk', 220), ('walk', 220), ('walk', 220), ('walk', 220), ('walk', 217)]),
    ('done', 44850),
    1,
    ('done', 0),
    ('done', 0),
    ('caught', 0),
    ('caught', 0, 11),
    ('caught', 0, 12),
    ('caught', 0, 13),
    ('caught', 315, 13),
    (27, ['else', 'finally 27'], None),
    (27, ['else', 'finally 27'], None),
    (27, ['inner', 'finally 27', 'outer None True'], 'KeyError'),
    (None, None, None),
    ('done', 27, 'ValueError'),
    ('done', 27, 'ValueError'),
    ('caught', 27, 'ValueError', 'ZeroDivisionError'),
    (None, None, None),
    ('done', 0),
    ('done', 0),
    ('reraised', [('reraise', 360)]),
    (None, None, None),
    (['KeyError', 'KeyError'], 2000),
    (['KeyError', 'KeyError'], 2000),
    (None, None, None),
    (10500, ['finally']),
    (10500, ['except', 'finally']),
    (10500, ['finally']),
    ('early', 1500),
    ('early', 1500),
    ('end', 2001),
    (None, None, None),
    ('from handler', 50),
    ('from handler', 50),
    (None, None, None),
    482,
    482,
    963,
    963,
    ('done', 6551),
    ('done', 14101),
    ('caught', 14101),
    (913316755, 48),
    (913316755, 48),
    (170397606, 318),
    (170397606, 318),
    (6917529027641086354500, 73),
    (6917529027641086354500, 73),
    3100,
    2995,
    3100,
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
