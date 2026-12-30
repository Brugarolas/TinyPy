"""Range loops with a try statement in their body: without the JIT the loop
gets a fast copy (hir_version.c) that keeps its own try statements and
handlers, but leaves for the generic copy wherever a handler goes back to
the rest of the body (version_handlers): after an exception the loop goes
on there. An exception can leave the try body at any point: the handler,
and whatever runs after, must see the locals as they were then. Values are
CPython's."""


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


def never_raises(n):
    total = 0
    for i in range(n):
        try:
            t = (i, i * 2)
            total += t[0] + t[1]
        except ZeroDivisionError:
            total = 0
    return total


def raises_at(n, k):
    total = 0
    caught = 0
    for i in range(n):
        try:
            t = (i, i * 3)
            total += t[0] + t[1] // (i - k)
        except ZeroDivisionError:
            caught += 1
            total -= 1
        total += 1
    return total, caught


def raises_often(n):
    total = 0
    for i in range(n):
        try:
            total += 100 // (i % 3)
        except ZeroDivisionError:
            total += 7
    return total


def partial_updates(n, k):
    # The handler sees what the try body did before raising.
    total = 0
    count = 0
    seen = []
    for i in range(n):
        try:
            total += i
            count += 1
            q = 10 // (i - k)
            total += q
        except ZeroDivisionError:
            seen.append((total, count))
    return total, count, seen


def handler_continue(n, k):
    total = 0
    for i in range(n):
        try:
            x = 50 // (i % k)
        except ZeroDivisionError:
            continue
        total += x
    return total


def handler_break(n, k):
    total = 0
    for i in range(n):
        try:
            total += 1000 // (k - i)
        except ZeroDivisionError:
            break
    return total, i


def handler_return(n, k):
    total = 0
    for i in range(n):
        try:
            t = (i, i + 1)
            total += t[0] * t[1] // (k - i)
        except ZeroDivisionError:
            return 'returned', total, t
    return total


def handler_reraises(n, k):
    total = 0
    try:
        for i in range(n):
            try:
                total += 1 // (k - i)
            except ZeroDivisionError:
                total = -total
                raise
    except ZeroDivisionError as e:
        return 'outer', total, tb_lines(e)
    return total


def nested_try_in_handler(n):
    log = []
    for i in range(n):
        try:
            x = 10 // (i % 4)
        except ZeroDivisionError:
            try:
                y = [1, 2][i % 5]
            except IndexError:
                y = -1
            log.append((i, y))
    return log


def try_finally(n, k):
    log = []
    total = 0
    try:
        for i in range(n):
            try:
                total += 10 // (k - i)
            finally:
                total += 1
    except ZeroDivisionError:
        log.append(total)
    return total, log


def try_except_finally(n, k):
    total = 0
    for i in range(n):
        try:
            total += 10 // (k - i)
        except ZeroDivisionError:
            total -= 100
            continue
        finally:
            total += 1
    return total


def try_except_finally_falls(n, k):
    # The handler goes on into the finally clause, inside the try statement:
    # the loop is not versioned (no point of the generic copy to go to).
    total = 0
    for i in range(n):
        try:
            total += 10 // (k - i)
        except ZeroDivisionError:
            total -= 100
        finally:
            total += 1
    return total


def binding_across_try(n, k):
    # Bound before the try, read after it: the handler path must see it.
    total = 0
    for i in range(n):
        t = (i, i + 2)
        try:
            x = 1 // (i - k)
        except ZeroDivisionError:
            total += 1000
        total += t[0] + t[1]
    return total

def call_in_handler(d, n):
    # A call in the handler, the arithmetic after the try statement.
    total = 0
    missing = []
    for i in range(n):
        try:
            x = d[i]
        except KeyError:
            missing.append(i)
        total += i * 3 % 5
    return total, len(missing)


def construct_in_handler(n, k):
    total = 0
    for i in range(n):
        try:
            total += 10 // (k - i)
        except ZeroDivisionError:
            p = P(i, -i)
            total += p.x * 2 + p.y
    return total

def plain_reference(n):
    # No try statement: versioned in every build that versions range loops.
    total = 0
    for i in range(n):
        total += i * 3 % 5
    return total

def try_else(n, k):
    total = 0
    elses = 0
    for i in range(n):
        try:
            v = 12 // (i % k)
        except ZeroDivisionError:
            v = -1
        else:
            elses += 1
            v += 1
        total += v
    return total, elses


def except_as(n):
    msgs = []
    for i in range(n):
        try:
            [][i]
        except IndexError as e:
            msgs.append(str(e)) if i < 2 else None
    return msgs, 'e' in locals()


def handler_reads_tuple(n, k):
    out = []
    for i in range(n):
        try:
            t = (i, -i)
            r = t[0] // (i - k)
        except ZeroDivisionError:
            out.append(t)
    return out, t


def handler_changes_type(n, k):
    total = 0
    for i in range(n):
        try:
            total += i // (k - i)
        except ZeroDivisionError:
            total = float(total) + 0.5
    return total


def handler_rebinds_tuple(n, k):
    total = 0
    t = (0, 0)
    for i in range(n):
        try:
            t = (i, i + 1)
            total += t[0] + t[1] // (k - i)
        except ZeroDivisionError:
            t = 'not a tuple'
        total += len(t)
    return total, t


def objects(n, k):
    total = 0
    for i in range(n):
        try:
            p = P(i, i + 1)
            total += p.x * 2 + p.y // (k - i)
        except ZeroDivisionError:
            total = -total
    return total


def lists(n, k):
    total = 0
    for i in range(n):
        try:
            p = [i, 1]
            p[0] = i + 2
            total += p[0] + p[1] // (k - i)
        except ZeroDivisionError:
            total += 1000
    return total


def inner_loop_in_try(n, m, k):
    total = 0
    for i in range(n):
        try:
            for j in range(m):
                total += (i * j) // (k - j)
        except ZeroDivisionError:
            total += 1
    return total


def try_in_inner_loop(n, m, k):
    total = 0
    for i in range(n):
        for j in range(m):
            try:
                total += i // (j - k)
            except ZeroDivisionError:
                total -= 1
    return total


def calls_in_try(n, k):
    total = 0
    for i in range(n):
        try:
            t = (abs(i - k), i)
            total += t[0] * 2 + t[1] // (i - k)
        except ZeroDivisionError:
            total += len(str(i))
        u = (i, total)
        total = u[1] + u[0] % 3
    return total


def uncaught_traceback(n, k):
    total = 0
    try:
        for i in range(n):
            try:
                total += 1 // (k - i)
            except KeyError:
                total = -1
    except ZeroDivisionError as e:
        return total, tb_lines(e)
    return total


def handler_locals(n, k):
    total = 0
    found = None
    for i in range(n):
        try:
            t = (i, i)
            total += t[0] // (k - i)
        except ZeroDivisionError:
            found = sorted(name for name in locals() if not name.startswith('.'))
    return total, found


def deletes_in_try(n, k):
    total = 0
    for i in range(n):
        x = i
        try:
            del x
            total += 10 // (k - i)
        except ZeroDivisionError:
            total += 'x' in locals()
    return total


def mixed_types(xs):
    total = 0
    for i in range(len(xs)):
        try:
            t = (xs[i], i)
            total += t[0] + t[1]
        except TypeError:
            total += 1000
    return total


def big_ints(n):
    total = 1
    for i in range(n):
        try:
            total = total * 3 + i
        except OverflowError:
            total = 0
    return total % 1000003


def two_tries(n, k):
    a = b = 0
    for i in range(n):
        try:
            a += 10 // (k - i)
        except ZeroDivisionError:
            a = -a
        try:
            b += 10 // (2 * k - i)
        except ZeroDivisionError:
            b = -b
    return a, b


CALLS = []
for _ in range(3):
    CALLS += ['never_raises(3000)', 'raises_at(3000, 1500)', 'raises_at(3000, -1)', 'raises_often(3000)',
              'partial_updates(3000, 2000)', 'handler_continue(3000, 7)', 'handler_break(3000, 2500)',
              'handler_break(30, 100)', 'handler_return(3000, 1234)', 'handler_return(30, 100)',
              'handler_reraises(3000, 1777)', 'nested_try_in_handler(40)', 'try_finally(3000, 2222)',
              'try_finally(30, 100)', 'try_except_finally(3000, 1000)', 'try_except_finally_falls(3000, 1000)', 'binding_across_try(3000, 1500)', 'call_in_handler({i: i for i in range(0, 3000, 3)}, 3000)', 'construct_in_handler(3000, 1700)', 'plain_reference(3000)', 'try_else(3000, 9)', 'except_as(20)',
              'handler_reads_tuple(3000, 2500)', 'handler_changes_type(3000, 1500)', 'handler_rebinds_tuple(3000, 1200)',
              'objects(3000, 2900)', 'objects(3000, -1)', 'lists(3000, 1111)', 'inner_loop_in_try(300, 20, 10)',
              'try_in_inner_loop(300, 20, 10)', 'calls_in_try(3000, 1999)', 'uncaught_traceback(3000, 2345)',
              'handler_locals(3000, 2000)', 'deletes_in_try(3000, 2001)', 'mixed_types(list(range(500)))',
              "mixed_types(list(range(300)) + ['x'] + list(range(50)))", 'big_ints(200)', 'two_tries(3000, 1000)']


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    13495500,
    (4507527, 1),
    (4507497, 0),
    157000,
    (4496504, 3000, [(1998977, 2001)]),
    51879,
    (7069, 2500),
    (340, 29),
    ('returned', 9442713, (1234, 1235)),
    103,
    ('outer', -1, [('handler_reraises', 113)]),
    [(0, 1), (4, -1), (8, -1), (12, -1), (16, 2), (20, 1), (24, -1), (28, -1), (32, -1), (36, 2)],
    (2250, [2250]),
    (30, []),
    905,
    905,
    9004000,
    (6000, 2000),
    405,
    6000,
    (12673, 2666),
    (['list index out of range', 'list index out of range'], False),
    ([(2500, -2500)], (2999, -2999)),
    -4473.5,
    (4498512, (2999, 3000)),
    -7858850,
    8994000,
    4502500,
    864794,
    -6770,
    5002007,
    (1, [('uncaught_traceback', 341)]),
    (-2978, ['found', 'i', 'k', 'n', 't', 'total']),
    -994,
    249500,
    108200,
    667383,
    (-2049, -1049),
    13495500,
    (4507527, 1),
    (4507497, 0),
    157000,
    (4496504, 3000, [(1998977, 2001)]),
    51879,
    (7069, 2500),
    (340, 29),
    ('returned', 9442713, (1234, 1235)),
    103,
    ('outer', -1, [('handler_reraises', 113)]),
    [(0, 1), (4, -1), (8, -1), (12, -1), (16, 2), (20, 1), (24, -1), (28, -1), (32, -1), (36, 2)],
    (2250, [2250]),
    (30, []),
    905,
    905,
    9004000,
    (6000, 2000),
    405,
    6000,
    (12673, 2666),
    (['list index out of range', 'list index out of range'], False),
    ([(2500, -2500)], (2999, -2999)),
    -4473.5,
    (4498512, (2999, 3000)),
    -7858850,
    8994000,
    4502500,
    864794,
    -6770,
    5002007,
    (1, [('uncaught_traceback', 341)]),
    (-2978, ['found', 'i', 'k', 'n', 't', 'total']),
    -994,
    249500,
    108200,
    667383,
    (-2049, -1049),
    13495500,
    (4507527, 1),
    (4507497, 0),
    157000,
    (4496504, 3000, [(1998977, 2001)]),
    51879,
    (7069, 2500),
    (340, 29),
    ('returned', 9442713, (1234, 1235)),
    103,
    ('outer', -1, [('handler_reraises', 113)]),
    [(0, 1), (4, -1), (8, -1), (12, -1), (16, 2), (20, 1), (24, -1), (28, -1), (32, -1), (36, 2)],
    (2250, [2250]),
    (30, []),
    905,
    905,
    9004000,
    (6000, 2000),
    405,
    6000,
    (12673, 2666),
    (['list index out of range', 'list index out of range'], False),
    ([(2500, -2500)], (2999, -2999)),
    -4473.5,
    (4498512, (2999, 3000)),
    -7858850,
    8994000,
    4502500,
    864794,
    -6770,
    5002007,
    (1, [('uncaught_traceback', 341)]),
    (-2978, ['found', 'i', 'k', 'n', 't', 'total']),
    -994,
    249500,
    108200,
    667383,
    (-2049, -1049),
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
