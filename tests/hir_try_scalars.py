"""Range loops inside a try, in a function whose only special control is its
try statements (PyHirCfg::handlers_only): without the JIT their fast copy
keeps a tuple, a list or an instance bound in the loop virtual (hir_ea.c
plan_scalars) unless a handler may read it (handler_live_locals). An
exception can leave the loop at any point: whatever the handler, a finally
or the code after reads must be there. Values are CPython's."""


class P:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def tb_lines(e):
    out = []
    tb = e.__traceback__
    while tb is not None:
        out.append((tb.tb_frame.f_code.co_name, tb.tb_lineno))
        tb = tb.tb_next
    return out


def around_list(n):
    total = 0
    try:
        for i in range(n):
            p = [i, 1]
            p[0] = i + 2
            p[-1] = 3
            total += p[0] + p[1]
    except KeyError:
        total -= 1
    return total


def around_tuple(n, k):
    total = 0
    try:
        for i in range(n):
            t = (i, i * 3)
            total += t[0] + t[1] // (i - k)
    except ZeroDivisionError:
        total = -total
    return total


def around_object(n):
    total = 0
    try:
        for i in range(n):
            p = P(i, i + 1)
            total += p.x * 2 + p.y
    except AttributeError:
        total = -1
    return total


def handler_reads(n, k):
    # The handler reads the binding: it must be the last one built.
    try:
        for i in range(n):
            p = [i, i * 2]
            if i == k:
                raise ValueError(i)
    except ValueError:
        return 'caught', p
    return 'done', p


def handler_reads_used(n, k):
    # Used in the loop (worth keeping virtual) and read by the handler.
    total = 0
    try:
        for i in range(n):
            p = [i, i * 2]
            total += p[0] + p[1]
            if i == k:
                raise ValueError(i)
    except ValueError:
        return 'caught', p, total
    return 'done', p, total


def finally_reads_used(n, k):
    log = []
    try:
        try:
            for i in range(n):
                t = (i, -i)
                log.append(t[0] - t[1]) if i % 1000 == 0 else None
                x = 100 // (k - i)
        finally:
            log.append(('finally', t))
    except ZeroDivisionError:
        log.append('outer')
    return log


def after_reads_used(n, k):
    p = None
    total = 0
    try:
        for i in range(n):
            p = (i, i + 1)
            total += p[0] * p[1]
            q = 10 // (i - k)
    except ZeroDivisionError:
        pass
    return p, total


def handler_types(n, k):
    # A local an int before the try, a str when the exception leaves the loop.
    v = 0
    total = 0
    try:
        for i in range(n):
            t = (i, i)
            total += t[0] + t[1]
            v = 'abc' if i == k else i
            if i == k:
                raise KeyError(i)
    except KeyError:
        return v + '!', total
    return v, total


def after_reads(n, k):
    p = None
    try:
        for i in range(n):
            p = (i, i + 1)
            q = 10 // (i - k)
    except ZeroDivisionError:
        pass
    return p


def finally_reads(n, k):
    log = []
    try:
        for i in range(n):
            p = [i, i + 5]
            if i == k:
                break
    finally:
        log.append(p[1])
    return log


def finally_raises(n, k):
    log = []
    try:
        try:
            for i in range(n):
                t = (i, -i)
                x = 100 // (k - i)
        finally:
            log.append(('finally', t))
    except ZeroDivisionError:
        log.append('outer')
    return log


def returns_inside(n, k):
    try:
        for i in range(n):
            p = [i, 7]
            if i == k:
                return p[0] + p[1]
    except KeyError:
        return -1
    return None


def traceback_line(n, k):
    try:
        for i in range(n):
            p = (i, i)
            x = p[0] // (i - k)
    except ZeroDivisionError as e:
        return tb_lines(e)
    return None


def nested_tries(n):
    total = 0
    try:
        for i in range(n):
            p = [i, 2]
            total += p[0] * p[1]
    except KeyError:
        total = -1
    try:
        for i in range(n):
            t = (i, i)
            total -= t[0]
    except KeyError:
        total = -2
    return total


def handler_locals(n, k):
    # locals() sees what it sees of a binding nothing reads any more; CPython
    # shows the last one, so only its presence is compared here.
    try:
        for i in range(n):
            p = (i, i)
            y = 1 // (i - k)
    except ZeroDivisionError:
        return 'p' in locals()
    return False


def deletes(n):
    total = 0
    try:
        for i in range(n):
            p = [i, 1]
            total += p[0]
            del p
    except NameError:
        total = -1
    return total


def mixed_types(xs):
    total = 0
    try:
        for i in range(len(xs)):
            t = (xs[i], i)
            total += t[0] + t[1]
    except TypeError:
        return 'type', total
    return total


CALLS = []
for _ in range(3):
    CALLS += ['around_list(3000)', 'around_tuple(3000, -1)', 'around_tuple(3000, 1500)', 'around_object(3000)',
              'handler_reads(3000, 2000)', 'handler_reads(10, 100)', 'handler_reads_used(3000, 2000)',
              'finally_reads_used(3000, 1500)', 'after_reads_used(3000, 2222)', 'handler_types(3000, 1700)', 'after_reads(3000, 1999)', 'after_reads(50, -5)',
              'finally_reads(3000, 2500)', 'finally_reads(30, 100)', 'finally_raises(3000, 1200)',
              'returns_inside(3000, 1234)', 'returns_inside(30, 100)', 'traceback_line(3000, 777)',
              'nested_tries(3000)', 'handler_locals(3000, 100)', 'deletes(3000)',
              'mixed_types(list(range(500)))', "mixed_types(list(range(300)) + ['x'])"]


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    4513500,
    4504497,
    -1092467,
    13498500,
    ('caught', [2000, 4000]),
    ('done', [9, 18]),
    ('caught', [2000, 4000], 6003000),
    [0, 2000, ('finally', (1500, -1500)), 'outer'],
    ((2222, 2223), 3661820448),
    ('abc!', 2891700),
    (1999, 2000),
    (49, 50),
    [2505],
    [34],
    [('finally', (1200, -1200)), 'outer'],
    1241,
    None,
    [('traceback_line', 181)],
    4498500,
    True,
    4498500,
    249500,
    ('type', 89700),
    4513500,
    4504497,
    -1092467,
    13498500,
    ('caught', [2000, 4000]),
    ('done', [9, 18]),
    ('caught', [2000, 4000], 6003000),
    [0, 2000, ('finally', (1500, -1500)), 'outer'],
    ((2222, 2223), 3661820448),
    ('abc!', 2891700),
    (1999, 2000),
    (49, 50),
    [2505],
    [34],
    [('finally', (1200, -1200)), 'outer'],
    1241,
    None,
    [('traceback_line', 181)],
    4498500,
    True,
    4498500,
    249500,
    ('type', 89700),
    4513500,
    4504497,
    -1092467,
    13498500,
    ('caught', [2000, 4000]),
    ('done', [9, 18]),
    ('caught', [2000, 4000], 6003000),
    [0, 2000, ('finally', (1500, -1500)), 'outer'],
    ((2222, 2223), 3661820448),
    ('abc!', 2891700),
    (1999, 2000),
    (49, 50),
    [2505],
    [34],
    [('finally', (1200, -1200)), 'outer'],
    1241,
    None,
    [('traceback_line', 181)],
    4498500,
    True,
    4498500,
    249500,
    ('type', 89700),
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
