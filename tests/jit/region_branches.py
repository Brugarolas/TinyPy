"""Inlined callees that branch (if-conversion with SELECT).

Both sides of a branch are computed and the results selected; a join is
walked once. A guard failing on the side not taken resumes the interpreter at
the call, which redoes it: results must be exact either way.
"""


def piecewise(x, y):
    z = x + 3
    if z < y:
        z = z * 2
    else:
        z = z - y
    if z >= 10:
        return z + y
    return z - 1


def clamp(x, lo, hi):
    if x < lo:
        return lo
    if x > hi:
        return hi
    return x


def no_else(x):
    y = x * 3
    if y > 50:
        y = y - 50
    return y + 1


def nested(x):
    if x > 10:
        if x > 100:
            r = 3
        else:
            r = 2
    else:
        r = 1
    return r * x


def scale(x, f):
    if x > 0.5:
        return x * f
    return x / f


def run_piecewise(n):
    total = 0
    for i in range(n):
        total += piecewise(i & 255, 64)
    return total


def run_clamp(n):
    total = 0
    for i in range(n):
        total += clamp(i & 127, 20, 90)
    return total


def run_no_else(n):
    total = 0
    for i in range(n):
        total += no_else(i & 63)
    return total


def run_nested(n):
    total = 0
    for i in range(n):
        total += nested(i & 255)
    return total


def run_scale(n):
    total = 0.0
    for i in range(n):
        total += scale((i & 15) * 0.125, 4.0)
    return total


expected_piecewise = sum([piecewise(i & 255, 64) for i in range(2560)])
expected_clamp = sum([clamp(i & 127, 20, 90) for i in range(2560)])
expected_no_else = sum([no_else(i & 63) for i in range(2560)])
expected_nested = sum([nested(i & 255) for i in range(2560)])
expected_scale = sum([scale((i & 15) * 0.125, 4.0) for i in range(2560)])
for _ in range(20):
    assert run_piecewise(2560) == expected_piecewise
    assert run_clamp(2560) == expected_clamp
    assert run_no_else(2560) == expected_no_else
    assert run_nested(2560) == expected_nested
    assert run_scale(2560) == expected_scale


# The side not taken overflows (int64 in TinyPy): the call is redone by the
# interpreter, so the result is the taken side's.
BIG = 2 ** 62


def careful(x, big):
    if x > 0:
        return x + 1
    return big * 4


def run_careful(n, big):
    total = 0
    for i in range(n):
        total += careful(i + 1, big)
    return total


for _ in range(20):
    assert run_careful(1000, 1) == sum(range(2, 1002))
assert run_careful(1000, BIG) == sum(range(2, 1002))


# A float argument mid-loop changes the type the inlined body expects.
def run_mixed(n):
    total = 0
    for i in range(n):
        x = i & 255
        if i == n - 4:
            x = 7.5
        total += clamp(x, 20, 90)
    return total


for _ in range(20):
    expected = sum([clamp(i & 255, 20, 90) for i in range(2000)])
    expected += clamp(7.5, 20, 90) - clamp((2000 - 4) & 255, 20, 90)
    assert run_mixed(2000) == expected
