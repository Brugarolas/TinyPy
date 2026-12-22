# Float ** with the exponents dmath_pow computes from a square root and
# multiplications (-1.5, 1.5, -0.5, 0.5, 2, -2, 3, -1): native regions emit
# the same operations, so a hot loop and a cold call must agree bit for bit,
# and the special bases (zero, negative, infinite, nan, out of range) keep
# openlibm's answers.
import math

EXPS = [-1.5, 1.5, -0.5, 0.5, 2.0, -2.0, 3.0, -1.0, 0.25, -3.0]
BASES = [0.5, 1.0, 2.0, 2.5, 7.25, 1e-3, 123456.789, 1e100, 1e-100]


def hot(bases, e, n):
    total = 0.0
    for i in range(n):
        for b in bases:
            total += b ** e
    return total


def cold(bases, e):
    total = 0.0
    for b in bases:
        total += math.pow(b, e)
    return total


for e in EXPS:
    expected = cold(BASES, e)
    got = hot(BASES, e, 200)
    assert got == expected * 200 or abs(got - expected * 200) <= 1e-9 * abs(got), (e, got, expected)
    # the loop body alone, per element, must equal the builtin exactly
    per = [b ** e for b in BASES]
    for _ in range(50):
        per2 = [b ** e for b in BASES]
        assert per2 == per, (e, per2, per)
    assert per == [math.pow(b, e) for b in BASES], e


def special(x, e):
    try:
        return x ** e
    except ZeroDivisionError:
        return float("inf")
    except OverflowError:
        return float("inf")


def run_special(n):
    out = []
    for i in range(n):
        out = [
            special(0.0, -1.5), special(0.0, 0.5), special(-4.0, -1.5), special(-4.0, 0.5),
            special(-2.0, 2.0), special(-2.0, 3.0), special(-2.0, -1.0), special(float("inf"), -1.5),
            special(float("inf"), 0.5), special(float("-inf"), 2.0), special(float("-inf"), 3.0),
            special(1e200, 1.5), special(1e-200, -1.5), special(1e200, 2.0), special(1e-200, -2.0),
        ]
    return out


first = run_special(1)
assert first[0] == float("inf"), first[0]
assert first[1] == 0.0
assert math.isnan(first[2]) and math.isnan(first[3])
assert first[4] == 4.0 and first[5] == -8.0 and first[6] == -0.5
assert first[7] == 0.0 and first[8] == float("inf")
assert first[9] == float("inf") and first[10] == float("-inf")
assert first[11] == float("inf") or first[11] > 1e299
assert first[12] == float("inf") or first[12] > 1e299
assert first[13] == float("inf") and first[14] == float("inf")
hot_special = run_special(300)
for a, b in zip(first, hot_special):
    assert (a == b) or (isinstance(a, float) and isinstance(b, float) and math.isnan(a) and math.isnan(b)), (a, b)
print("ok")
