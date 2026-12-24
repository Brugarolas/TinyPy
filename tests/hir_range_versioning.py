# Range loop versioning (interpreter builds): a `for i in range(...)` loop gets
# a fast copy entered through entry guards (a builtin range iterator, untraced
# frame, int/float accumulators and invariants) and the original loop as its
# generic copy. Every case must give the same result whichever copy runs.

def accumulate(n):
    t = 0
    for i in range(n):
        t += i * 2
    return t


def float_accumulator(n):
    t = 0.5
    for i in range(n):
        t = t * 2 + i
    return t


def str_accumulator(n):
    t = 'a'
    for i in range(n):
        t = t * 2
    return t


def bool_accumulator(n):
    t = True
    for i in range(n):
        t = t + i
    return t


class Num:
    def __init__(self, v):
        self.v = v

    def __add__(self, other):
        return Num(self.v + other * 10)

    def __mul__(self, other):
        return Num(self.v * other)


def object_accumulator(n):
    t = Num(1)
    for i in range(n):
        t = t + i * 2
    return t.v


def invariant(n, k):
    t = 0
    for i in range(n):
        t += i * k + 1
    return t


def nested(n):
    s = 0
    for i in range(n):
        for j in range(n):
            s += i * j - j
    return s


def unbound_before_loop(n):
    out = []
    for i in range(n):
        if i == 0:
            p = 0
        out.append(p + i)
        p = i * 3
    return out


def changes_type(n):
    t = 0
    for i in range(n):
        t = t + i
        if i == 2:
            t = str(t)
            break
    return t


def changed_by_call(n):
    t = 0
    for i in range(n):
        t = t + i
        exec('t = 1.5')
    return t


def exec_same_line(n):
    # exec runs between the constant assignment of k and its use, with no
    # line boundary in between; it cannot rebind the function's k.
    t = 0
    for i in range(n):
        j = i + 1; k = 5; t = t + j * 0 + len(str(exec('k = 100'))) * 0 + k * 2
    return t


def deleted(n):
    t = 0
    for i in range(n):
        u = t + i
        del t
        t = u * 2
    return t


def shifts(n):
    t = 1
    for i in range(n):
        t = (t << 1) ^ (i >> 1) | (i & 3)
    return t


def division(n):
    t = 0
    for i in range(1, n):
        t += (i * 7) // 3 + (i * 7) % 3 + i / 4
    return t


def literal_folding(n):
    t = 0
    for i in range(n):
        k = 3
        m = k * 4 + 1
        if m > 10:
            t += i * 2
        else:
            t -= 1
    return t


def not_a_builtin_range(n):
    def range(x):
        return [10, 20]
    t = 0
    for i in range(n):
        t += i * 2
    return t


def range_rebound_global(n):
    t = 0
    for i in range(n):
        t += i * 2
    return t


assert accumulate(10) == 90
assert float_accumulator(4) == 19.0
assert str_accumulator(3) == 'aaaaaaaa'
assert bool_accumulator(3) == 4
assert object_accumulator(3) == 61
assert invariant(5, 3) == 35
assert invariant(5, 0.5) == 10.0
try:
    invariant(3, 'x')
    raise AssertionError('str + int must raise')
except TypeError:
    pass
assert nested(4) == 12
assert unbound_before_loop(4) == [0, 1, 5, 9]
assert changes_type(5) == '3'
assert changed_by_call(3) == 3  # exec cannot rebind the caller's locals
assert exec_same_line(3) == 30  # k stays 5: exec binds its own k
assert deleted(3) == 8
assert shifts(6) == 91
assert abs(division(6) - 42.75) < 1e-12
assert literal_folding(10) == 90
assert not_a_builtin_range(5) == 60

# A rebound builtin: the call no longer produces a range iterator.
import builtins
saved = builtins.range
builtins.range = lambda n: [7, 8]
rebound = range_rebound_global(100)
builtins.range = saved
assert rebound == 30
assert range_rebound_global(4) == 12

# Traced frames run the generic copy: every line of the loop is seen.
try:
    import tinypy
    tracing = hasattr(tinypy, 'profiler_begin')
except ImportError:
    tracing = False

if tracing:
    def traced(n):
        t = 0
        for i in range(n):
            t += i * 2
        return t

    tinypy.profiler_begin()
    r = traced(5)
    tinypy.profiler_end()
    assert r == 20
    report = tinypy.profiler_report()
    hits = {}
    for records in report['records'].values():
        for line, count, _ in records:
            hits[line] = hits.get(line, 0) + count
    counts = sorted(hits.values())
    # def line, t = 0, return: once each; for: n + 1; body: n
    assert 5 in counts and 6 in counts, report
