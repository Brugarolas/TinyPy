"""A generator's loop fused into the loop consuming it (native.c,
TinyInlineSplice::fused): the consumer's region takes the generator object
over at each entry and gives it back, suspended where the native code left
it, at each exit. Whatever leaves the region (a type that changes, an int
that grows past 64 bits, a division by zero inside the generator, a break,
the fuel) must leave the generator exactly where CPython's would be: the
same generator is consumed on afterwards, by next(), list() or another loop.
Every function runs hot (CALLS repeats them). The values are CPython's."""
import sys


def evens(n):
    for i in range(n):
        yield i * 2


def odd_squares(n):
    for i in range(n):
        if i % 2:
            yield i * i


def countdown(n):
    while n > 0:
        yield n
        n -= 1


def with_setup(n, k):
    base = k * 3
    step = k + 1
    for i in range(n):
        yield base + i * step
    yield -1


def nested(n):
    for i in range(n):
        for j in range(3):
            yield i * 10 + j


def chunks(n, m):
    for i in range(n):
        s = 0
        for j in range(m):
            s += (i ^ j) & 7
        yield s


SCALE = 3


def scaled(n):
    for i in range(n):
        yield i * SCALE


def growing(n):
    x = 1
    for i in range(n):
        x = x * 3 + 1
        yield x


def mixed(n):
    for i in range(n):
        yield i if i < n // 2 else i + 0.5


def divides(xs):
    for x in xs:
        yield 1000 // x


def sum_loop(g):
    total = 0
    for x in g:
        total += x
    return total


def sum_evens(n):
    total = 0
    for x in evens(n):
        total += x
    return total


def count_odd_squares(n):
    total = 0
    count = 0
    for x in odd_squares(n):
        total += x
        count += 1
    return total, count


def sum_countdown(n):
    total = 0
    for x in countdown(n):
        total = total * 3 % 1000003 + x
    return total


def break_then_rest(n, stop):
    g = evens(n)
    total = 0
    for x in g:
        if x > stop:
            break
        total += x
    return total, next(g, 'done'), sum_loop(g)


def continue_some(n):
    total = 0
    for x in evens(n):
        if x % 3 == 0:
            continue
        total += x
    return total


def setup_and_tail(n, k):
    total = 0
    last = None
    for x in with_setup(n, k):
        total += x
        last = x
    return total, last


def nested_sum(n):
    total = 0
    for x in nested(n):
        total = total * 7 % 1000003 + x
    return total


def chunk_sum(n, m):
    total = 0
    for s in chunks(n, m):
        total += s
    return total


def scaled_sum(n):
    global SCALE
    total = 0
    for x in scaled(n):
        total += x
    SCALE = 3
    return total


def scaled_changed(n):
    # The consumer changes the global the generator reads, half way.
    global SCALE
    total = 0
    count = 0
    for x in scaled(n):
        total += x
        count += 1
        if count == n // 2:
            SCALE = 5
    SCALE = 3
    return total


def growing_sum(n):
    total = 0
    for x in growing(n):
        total += x % 1000003
    return total


def mixed_sum(n):
    total = 0
    for x in mixed(n):
        total += x
    return total


def divides_sum(xs):
    total = 0
    try:
        for x in divides(xs):
            total += x
    except ZeroDivisionError as e:
        tb = e.__traceback__
        names = []
        while tb is not None:
            names.append(tb.tb_frame.f_code.co_name)
            tb = tb.tb_next
        return 'zero', total, names
    return total


def resumed_later(n):
    # Half the generator by one loop, the rest by another.
    g = evens(n)
    first = 0
    k = 0
    for x in g:
        first += x
        k += 1
        if k == n // 2:
            break
    second = 0
    for x in g:
        second += x
    return first, second, list(g)


def manual_then_loop(n):
    g = countdown(n)
    a = next(g)
    b = next(g)
    total = 0
    for x in g:
        total += x
    return a, b, total


def closure_gen(n):
    k = 7

    def inner():
        for i in range(n):
            yield i * k

    total = 0
    for x in inner():
        total += x
    return total


def gen_with_try(n):
    try:
        for i in range(n):
            yield i
    finally:
        pass


def try_sum(n):
    total = 0
    for x in gen_with_try(n):
        total += x
    return total


def two_yields(n):
    for i in range(n):
        yield i
        yield -i


def two_sum(n):
    total = 0
    for x in two_yields(n):
        total = total * 3 % 1000003 + x
    return total


def floats(n):
    acc = 0.5
    for i in range(n):
        acc = acc * 1.25 % 7.0
        yield acc


def float_sum(n):
    total = 0.0
    for x in floats(n):
        total = total + x
    return total


def per_call(n):
    # A fresh generator at every call, each first resumed by the interpreter.
    total = 0
    for k in range(n):
        for x in evens(k % 9):
            total += x
    return total


def pair_loop(n):
    # Two loops over generators in one function: one region is fused.
    a = 0
    for x in evens(n):
        a += x
    b = 0
    for x in countdown(n):
        b += x
    return a, b


def alternate(k):
    # One FOR over generators of two functions: the region was fused with
    # one of them, the other is refused where it would be taken over.
    g = evens(200) if k % 2 else countdown(200)
    total = 0
    for x in g:
        total = total * 3 % 1000003 + x
    return total


def doubles(n):
    for i in range(n):
        yield i * 2


def triples(n):
    for i in range(n):
        yield i * 3


def twins(k):
    # Two generator functions alike but for a constant: only the function
    # tells the one the region was fused with from the other.
    g = doubles(300) if k % 3 else triples(300)
    total = 0
    for x in g:
        total = total * 7 % 1000003 + x
    return total


def uses_sent(n):
    acc = 0
    for i in range(n):
        got = yield acc
        acc += i if got is None else 1000


def uses_sent_truth(n):
    acc = 0
    for i in range(n):
        got = yield acc
        if got:
            acc += 1000
        else:
            acc += i


def sent_truth_sum(n):
    total = 0
    for x in uses_sent_truth(n):
        total += x % 1009
    return total


def sent_sum(n):
    total = 0
    for x in uses_sent(n):
        total += x % 1009
    return total


ROUND = [
    'sum_evens(1000)', 'count_odd_squares(1000)', 'sum_countdown(1000)', 'break_then_rest(1000, 500)',
    'break_then_rest(10, 100)', 'continue_some(1000)', 'setup_and_tail(500, 4)', 'nested_sum(300)',
    'chunk_sum(200, 30)', 'scaled_sum(1000)', 'scaled_changed(1000)', 'growing_sum(100)', 'mixed_sum(400)',
    'divides_sum([5, 4, 3, 2, 1] * 100)', 'divides_sum([5, 4, 3, 2, 1] * 100 + [0, 7])', 'resumed_later(400)',
    'manual_then_loop(500)', 'closure_gen(500)', 'try_sum(500)', 'two_sum(500)', 'float_sum(500)',
    'per_call(300)', 'pair_loop(500)', 'sum_loop(evens(700))', 'sum_loop(countdown(700))',
    'alternate(1)', 'alternate(2)', 'alternate(3)', 'alternate(4)', 'sent_sum(800)', 'sent_truth_sum(800)', 'twins(1)', 'twins(2)', 'twins(3)', 'twins(4)', 'twins(5)', 'twins(6)',
]

CALLS = ROUND + [c for c in ROUND for _ in range(4)] + ['sum_evens(100000)', 'chunk_sum(3000, 40)', 'nested_sum(20000)'] + ROUND


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    999000,
    (166666500, 500),
    839589,
    (62750, 504, 935244),
    (90, 'done', 0),
    665334,
    (629749, -1),
    678202,
    21000,
    1498500,
    2248000,
    45927024,
    79900.0,
    228300,
    ('zero', 228300, ['divides_sum', 'divides']),
    (39800, 119800, []),
    (500, 499, 124251),
    873250,
    124750,
    345914,
    1222.3333097122222,
    5546,
    (249500, 125250),
    489300,
    245350,
    666794,
    65004,
    666794,
    65004,
    397851,
    397851,
    972598,
    972598,
    458894,
    972598,
    972598,
    458894,
    999000,
    999000,
    999000,
    999000,
    (166666500, 500),
    (166666500, 500),
    (166666500, 500),
    (166666500, 500),
    839589,
    839589,
    839589,
    839589,
    (62750, 504, 935244),
    (62750, 504, 935244),
    (62750, 504, 935244),
    (62750, 504, 935244),
    (90, 'done', 0),
    (90, 'done', 0),
    (90, 'done', 0),
    (90, 'done', 0),
    665334,
    665334,
    665334,
    665334,
    (629749, -1),
    (629749, -1),
    (629749, -1),
    (629749, -1),
    678202,
    678202,
    678202,
    678202,
    21000,
    21000,
    21000,
    21000,
    1498500,
    1498500,
    1498500,
    1498500,
    2248000,
    2248000,
    2248000,
    2248000,
    45927024,
    45927024,
    45927024,
    45927024,
    79900.0,
    79900.0,
    79900.0,
    79900.0,
    228300,
    228300,
    228300,
    228300,
    ('zero', 228300, ['divides_sum', 'divides']),
    ('zero', 228300, ['divides_sum', 'divides']),
    ('zero', 228300, ['divides_sum', 'divides']),
    ('zero', 228300, ['divides_sum', 'divides']),
    (39800, 119800, []),
    (39800, 119800, []),
    (39800, 119800, []),
    (39800, 119800, []),
    (500, 499, 124251),
    (500, 499, 124251),
    (500, 499, 124251),
    (500, 499, 124251),
    873250,
    873250,
    873250,
    873250,
    124750,
    124750,
    124750,
    124750,
    345914,
    345914,
    345914,
    345914,
    1222.3333097122222,
    1222.3333097122222,
    1222.3333097122222,
    1222.3333097122222,
    5546,
    5546,
    5546,
    5546,
    (249500, 125250),
    (249500, 125250),
    (249500, 125250),
    (249500, 125250),
    489300,
    489300,
    489300,
    489300,
    245350,
    245350,
    245350,
    245350,
    666794,
    666794,
    666794,
    666794,
    65004,
    65004,
    65004,
    65004,
    666794,
    666794,
    666794,
    666794,
    65004,
    65004,
    65004,
    65004,
    397851,
    397851,
    397851,
    397851,
    397851,
    397851,
    397851,
    397851,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    458894,
    458894,
    458894,
    458894,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    972598,
    458894,
    458894,
    458894,
    458894,
    9999900000,
    420000,
    420993,
    999000,
    (166666500, 500),
    839589,
    (62750, 504, 935244),
    (90, 'done', 0),
    665334,
    (629749, -1),
    678202,
    21000,
    1498500,
    2248000,
    45927024,
    79900.0,
    228300,
    ('zero', 228300, ['divides_sum', 'divides']),
    (39800, 119800, []),
    (500, 499, 124251),
    873250,
    124750,
    345914,
    1222.3333097122222,
    5546,
    (249500, 125250),
    489300,
    245350,
    666794,
    65004,
    666794,
    65004,
    397851,
    397851,
    972598,
    972598,
    458894,
    972598,
    972598,
    458894,
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
