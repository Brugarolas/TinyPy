# Value numbering across statements (hir_gvn.c): a computation a fast local
# already holds is read from that local, and algebraic identities (x + 0,
# x * 1, ...) leave their operand, only where nothing can change the result:
# exact int/float operands, no store, call or line event in between.
import math


def index_sum(w, n):
    t = 0
    for i in range(n):
        a = i * w + 3
        b = i * w + 3
        t += a + b
    return t


# The local is rebound between two equal expressions.
def rebound(w, n):
    t = 0
    for i in range(n):
        a = i * w
        w = w + 1
        b = i * w
        t += a - b
    return t


# The holder is overwritten before the second computation.
def holder_overwritten(n):
    t = 0
    for i in range(n):
        a = i + 7
        a = 0
        b = i + 7
        t += a + b
    return t


# A call in between may rebind any local (exec can in TinyPy).
def with_exec(n):
    t = 0
    for i in range(n):
        a = i * 2
        exec('a = 5')
        b = i * 2
        t += b
    return t


def identities(n):
    t = 0
    for i in range(n):
        y = i * 1 + 0
        z = (i | 0) ^ 0
        u = (i << 0) >> 0
        v = (i & -1) // 1
        t += y - z + (i - 0) + u + v
    return t


def float_identities(n, x):
    out = []
    for i in range(n):
        out.append((x * 1, x * 1.0, x - 0, x - 0.0, x / 1, x + 0, x + 0.0))
    return out[-1]


def bool_plus_zero(flag):
    return flag + 0, flag * 1


def multiline(n, w):
    t = 0
    for i in range(n):
        a = (i * w
             + 1)
        b = (i * w +
             1)
        t += a * b
    return t


def same_line_reuse(x, y):
    return (x + y) * (x + y) - (x * y) + (x * y)


def check():
    assert index_sum(7, 1000) == sum([2 * (i * 7 + 3) for i in range(1000)])
    assert index_sum(0.5, 10) == sum([2 * (i * 0.5 + 3) for i in range(10)])
    w = 3
    expected = 0
    for i in range(50):
        expected += i * w - i * (w + 1)
        w += 1
    assert rebound(3, 50) == expected
    assert holder_overwritten(100) == sum([i + 7 for i in range(100)])
    assert with_exec(30) == sum([i * 2 for i in range(30)])
    assert identities(200) == sum([3 * i for i in range(200)])

    r = float_identities(3, -0.0)
    assert [math.copysign(1.0, v) for v in r] == [-1.0, -1.0, -1.0, -1.0, -1.0, 1.0, 1.0], r
    r = float_identities(3, math.inf)
    assert list(r) == [math.inf] * 7
    r = float_identities(3, math.nan)
    assert all([v != v for v in r])
    r = float_identities(3, 2.5)
    assert list(r) == [2.5] * 7
    r = float_identities(3, 7)
    assert r == (7, 7.0, 7, 7.0, 7.0, 7, 7.0)
    assert [type(v).__name__ for v in r] == ['int', 'float', 'int', 'float', 'float', 'int', 'float']

    t = bool_plus_zero(True)
    assert t == (1, 1) and type(t[0]) is int and type(t[1]) is int, t
    assert multiline(20, 3) == sum([(i * 3 + 1) ** 2 for i in range(20)])
    assert same_line_reuse(3, 4) == 49
    assert same_line_reuse(1.5, 2) == 12.25


check()
check()

# Again with the frame traced (generic paths, line events).
import tinypy
tinypy.profiler_begin()
check()
tinypy.profiler_end()
