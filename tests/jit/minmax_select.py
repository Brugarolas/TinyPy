# min()/max() of two ints or two floats are branch-free selects in native
# code (CSEL / FCSEL): ties keep the first argument, a NaN compares false
# (max(nan, 1.0) is nan, max(1.0, nan) is 1.0), -0.0 and 0.0 tie.

nan = float('nan')


def int_pairs(xs, ys):
    s = 0
    for i in range(len(xs)):
        s += max(xs[i], ys[i]) * 3 - min(xs[i], ys[i])
    return s


def float_pairs(xs, ys):
    out = []
    for i in range(len(xs)):
        out.append((max(xs[i], ys[i]), min(xs[i], ys[i])))
    return out


def running(xs):
    hi = xs[0]
    lo = xs[0]
    for x in xs:
        hi = max(hi, x)
        lo = min(x, lo)
    return hi, lo


def same(v):
    return 'nan' if v != v else (repr(v))


ints = [0, 1, -1, 5, 5, -1000000000000000000, 1000000000000000000, 3, -3, 1000000]
ints2 = [1, 0, -1, 5, -5, 1000000000000000000, -1000000000000000000, -3, 3, 999999]
extremes = [0, -9223372036854775807 - 1, 9223372036854775807, -1, 1]
floats = [0.0, -0.0, 1.5, nan, 2.0, nan, -1e308, float('inf'), 3.0, -2.5]
floats2 = [-0.0, 0.0, 1.5, 1.0, nan, nan, 1e308, 7.0, float('-inf'), -2.5]

for _ in range(30):
    assert int_pairs(ints, ints2) == 8000000000002000059
    assert [(same(a), same(b)) for a, b in float_pairs(floats, floats2)] == [('0.0', '0.0'), ('-0.0', '-0.0'), ('1.5', '1.5'), ('nan', 'nan'), ('2.0', '2.0'), ('nan', 'nan'), ('1e+308', '-1e+308'), ('inf', '7.0'), ('3.0', '-inf'), ('-2.5', '-2.5')]
    assert running(extremes) == (9223372036854775807, -9223372036854775808)
    assert tuple([same(v) for v in running(floats)]) == ('inf', '-1e+308')
