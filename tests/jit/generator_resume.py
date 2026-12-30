"""Generators whose loop has a yield inside and work enough per trip to be
compiled (RegCode::no_jit, TINYPY_JIT_RESUME_WORK): every resumption enters
native code after the YIELD_RESUME (a side entry of the loop's region), which
leaves again at the next yield. Nothing native outlives the suspension: the
entry checks every register, global, field and length again, so what the
consumer changes between two yields (a global's type, an object's shape, a
list's length or an item's type) is seen. send, throw and close at each
yield; a yield inside a try, the generator dropped there; exceptions raised in
the native part after a resumption. The values are CPython's."""
import gc


def lcg(n):
    x = 1
    for i in range(n):
        x = (x * 1103515245 + 12345) % 2147483648
        y = (x >> 3) ^ (x << 1)
        yield y % 97 + (x & 255) - (i % 7)


SCALE = 3


def with_global(n):
    acc = 0
    for i in range(n):
        acc = (acc * 31 + i * SCALE) % 1000003
        t = acc * 2 + acc // 8 - (i & 15) + (i % 3)
        yield t


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


def with_fields(p, n):
    for i in range(n):
        a = p.x * 3 + p.y - i
        b = (a * a + p.x) % 10007 - (p.y * 2)
        yield a + b


def with_list(xs, n):
    for i in range(n):
        k = i % len(xs)
        v = xs[k] * 2 + xs[0] - (i & 3)
        w = v * v % 1009 + k
        yield v + w


def two_yields(n):
    for i in range(n):
        a = (i * 7 + 3) % 101 + (i >> 1)
        got = yield a
        b = (a * 3 + (got or 0)) % 997 - (i & 7)
        got = yield b
        c = (b * b + a) % 1009 + (got or 0)
        yield c


def drive_global(n):
    global SCALE
    g = with_global(n)
    out = [next(g) for _ in range(20)]
    SCALE = 2.5
    out += [next(g) for _ in range(5)]
    SCALE = 'abc' if False else -4
    out += [next(g) for _ in range(5)]
    SCALE = 3
    out += [next(g) for _ in range(5)]
    return out


def drive_fields(n):
    p = Point(2, 5)
    g = with_fields(p, n)
    out = [next(g) for _ in range(20)]
    p.x = 1.5
    out += [next(g) for _ in range(3)]
    p.z = 9
    p.x = 4
    out += [next(g) for _ in range(3)]
    del p.y
    try:
        next(g)
    except AttributeError:
        out.append('attr')
    return out


def drive_list(n):
    xs = list(range(1, 50))
    g = with_list(xs, n)
    out = [next(g) for _ in range(30)]
    xs.append(7)
    out += [next(g) for _ in range(3)]
    del xs[5:]
    out += [next(g) for _ in range(5)]
    xs[0] = 2.5
    out += [next(g) for _ in range(3)]
    xs.clear()
    try:
        next(g)
    except ZeroDivisionError:
        out.append('empty')
    return out


def drive_send(n):
    g = two_yields(n)
    out = [next(g)]
    for i in range(60):
        out.append(g.send(i if i % 3 else None))
    return out


# A local the resumption writes (the value sent) changes type between two
# yields: an int for a while, then a float, then an int again.
def typed_send(n):
    x = 0
    for i in range(n):
        y = (x * 3 + i) % 101 + x // 2 - (i % 5) + x * x % 7
        x = yield y


# The same with a first use of the value sent that cannot overflow (a
# float's bits read as an int would not leave by an overflow check).
def typed_add(n):
    x = 0
    for i in range(n):
        t = x + 1
        y = t + i - (i % 5) + (t - 2) + (i % 7) - (i % 3) + t
        x = yield y


def drive_typed(n, maker):
    g = maker(n)
    out = [next(g)]
    for i in range(40):
        out.append(g.send(i))
    for i in range(10):
        out.append(g.send(i + 0.5))
    for i in range(10):
        out.append(g.send(i * 2))
    return out


def guarded(n, log):
    try:
        for i in range(n):
            a = (i * 13 + 7) % 211 + (i >> 2)
            b = (a * a - i) % 1009 + (a & 31)
            try:
                got = yield a + b
            except KeyError as e:
                log.append('key %s' % e)
                got = -1
            c = (b * 3 + (got or 0)) % 1013 - (i & 3)
            yield c
    except ValueError as e:
        log.append('value %s' % e)
        yield -2
    finally:
        log.append('finally')


def drive_throw(n, at):
    log = []
    g = guarded(n, log)
    out = [next(g) for _ in range(at)]
    try:
        out.append(g.throw(KeyError('k')))  # caught at the first yield only
        out += [next(g) for _ in range(3)]
        out.append(g.throw(ValueError('v')))
    except KeyError:
        out.append('key escaped')
    g.close()
    out.append(log[:])
    return out


def drive_close(n, at):
    log = []
    g = guarded(n, log)
    out = [next(g) for _ in range(at)]
    g.close()
    out.append(log[:])
    try:
        next(g)
    except StopIteration:
        out.append('stopped')
    return out


def collect(*over):
    """Collections that find a dropped generator unreachable: a frame's dead
    registers are roots too (TinyPy has no reference counts), so this call's
    sixteen arguments are written over them first."""
    gc.collect()
    gc.collect()


def drive_abandon(n, at):
    log = []
    g = guarded(n, log)
    out = [next(g) for _ in range(at)]
    g = None
    _ = None
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    out.append(log[:])
    return out


def raising(xs):
    for i in range(len(xs)):
        a = (i * 5 + 1) % 97 + (i >> 2)
        b = (a * 3 + i) % 89 - (i & 3)
        yield a + b
        c = 1000 // xs[i] + a - b
        yield c


def drive_raising(xs):
    out = []
    try:
        for v in raising(xs):
            out.append(v)
    except ZeroDivisionError:
        out.append('zero')
    return out[-4:], len(out)


def catching(xs):
    bad = 0
    for i in range(len(xs)):
        a = (i * 5 + 1) % 97 + (i >> 2)
        b = (a * 3 + i) % 89 - (i & 3)
        try:
            c = 1000 // xs[i] + a - b
        except ZeroDivisionError:
            bad += 1
            c = -bad
        yield c


def floats(n):
    x = 0.5
    for i in range(n):
        x = (x * 3.7) % 1.0
        y = x * x - 0.25 * x + (i % 5) * 0.125
        z = y * 2.0 - x / 3.0 + 1.0
        yield z


def plain_sum(values):
    """A float sum in order (sum() of floats compensates its rounding in
    CPython since 3.12, which TinyPy's does not: not what this tests)."""
    total = 0.0
    for v in values:
        total += v
    return total


def overflow(n):
    x = 1
    for i in range(n):
        x = x * 3 + 1
        y = (x % 1000003) * 7 - (i & 5) + (x & 255)
        yield y


XS = list(range(1, 400))

CALLS = [
    'sum(lcg(20000))', 'list(lcg(20))', 'sum(lcg(20000))',
    'drive_global(5000)', 'drive_global(5000)',
    'drive_fields(5000)', 'drive_fields(5000)',
    'drive_list(5000)', 'drive_list(5000)',
    'drive_send(1000)', 'drive_send(1000)',
    'drive_typed(1000, typed_send)', 'drive_typed(1000, typed_send)',
    'drive_typed(1000, typed_add)', 'drive_typed(1000, typed_add)',
    'drive_throw(1000, 1)', 'drive_throw(1000, 2)', 'drive_throw(1000, 31)', 'drive_throw(1000, 30)',
    'drive_close(1000, 1)', 'drive_close(1000, 2)', 'drive_close(1000, 41)',
    'drive_abandon(1000, 11)', 'drive_abandon(1000, 12)',
    'drive_raising(XS)', 'drive_raising(XS + [0, 5])', 'drive_raising(XS)',
    'sum(catching(XS * 10))', 'sum(catching([1, 0, 3] * 300))',
    'list(floats(50))[-3:]', 'plain_sum(floats(20000))',
    'sum(overflow(100))', 'list(overflow(60))[-2:]',
]


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    3444219,
    [194, 240, 200, 124, 59, 157, 66, 142, 206, 310, 79, 325, 167, 316, 100, 169, 141, 294, 210, 175],
    3444219,
    [0, 6, 210, 6537, 202785, 2036467, 1505429, 2043389, 1720128, 199054, 1921014, 51607, 1600168, 730512, 1396257, 784307, 939034, 1485057, 1411722, 1263455, 917156.0, 806937.0, 1640249.0, 1972862.0, 1658818.0, 423232.0, 370188.0, 850811.0, 875168.0, 1630218.0, 1662156.0, 527323.0, 1472635.0, 1026714.0, 2078291.0],
    [0, 6, 210, 6537, 202785, 2036467, 1505429, 2043389, 1720128, 199054, 1921014, 51607, 1600168, 730512, 1396257, 784307, 939034, 1485057, 1411722, 1263455, 917156.0, 806937.0, 1640249.0, 1972862.0, 1658818.0, 423232.0, 370188.0, 850811.0, 875168.0, 1630218.0, 1662156.0, 527323.0, 1472635.0, 1026714.0, 2078291.0],
    [124, 102, 82, 64, 48, 34, 22, 12, 4, -2, -6, -8, -8, -6, -2, 4, 12, 22, 34, 48, 91.25, 112.25, 135.25, 24, 36, 50, 'attr'],
    [124, 102, 82, 64, 48, 34, 22, 12, 4, -2, -6, -8, -8, -6, -2, 4, 12, 22, 34, 48, 91.25, 112.25, 135.25, 24, 36, 50, 'attr'],
    [12, 21, 32, 45, 136, 161, 188, 217, 388, 429, 472, 517, 768, 825, 884, 945, 267, 340, 415, 492, 903, 992, 74, 167, 658, 763, 870, 979, 541, 662, 785, 910, 552, 75, 94, 0, 31, 44, 83.75, 103.75, 63.75, 'empty'],
    [12, 21, 32, 45, 136, 161, 188, 217, 388, 429, 472, 517, 768, 825, 884, 945, 267, 340, 415, 492, 903, 992, 74, 167, 658, 763, 870, 979, 541, 662, 785, 910, 552, 75, 94, 0, 31, 44, 83.75, 103.75, 63.75, 'empty'],
    [3, 9, 85, 10, 29, 855, 18, 52, 711, 25, 72, 174, 33, 95, 999, 40, 115, 164, 48, 138, 949, 55, 158, 825, 63, 189, 494, 70, 209, 392, 78, 232, 456, 85, 252, 56, 93, 275, 80, 100, 295, 391, 7, 15, 275, 14, 35, 276, 22, 66, 391, 29, 86, 414, 37, 109, 874, 44, 129, 599, 52],
    [3, 9, 85, 10, 29, 855, 18, 52, 711, 25, 72, 174, 33, 95, 999, 40, 115, 164, 48, 138, 949, 55, 158, 825, 63, 189, 494, 70, 209, 392, 78, 232, 456, 85, 252, 56, 93, 275, 80, 100, 295, 391, 7, 15, 275, 14, 35, 276, 22, 66, 391, 29, 86, 414, 37, 109, 874, 44, 129, 599, 52],
    [0, 0, 4, 11, 12, 21, 26, 27, 29, 34, 45, 47, 50, 56, 56, 64, 68, 75, 76, 80, 90, 91, 93, 98, 104, 111, 13, 19, 19, 22, 31, 38, 39, 43, 48, 54, 56, 61, 67, 69, 77, 41.75, 46.75, 54.75, 56.75, 66.75, 65.75, 67.75, 70.75, 76.75, 88.75, 50, 61, 66, 72, 84, 92, 101, 104, 14, 24],
    [0, 0, 4, 11, 12, 21, 26, 27, 29, 34, 45, 47, 50, 56, 56, 64, 68, 75, 76, 80, 90, 91, 93, 98, 104, 111, 13, 19, 19, 22, 31, 38, 39, 43, 48, 54, 56, 61, 67, 69, 77, 41.75, 46.75, 54.75, 56.75, 66.75, 65.75, 67.75, 70.75, 76.75, 88.75, 50, 61, 66, 72, 84, 92, 101, 104, 14, 24],
    [1, 1, 4, 10, 13, 21, 27, 23, 26, 32, 40, 43, 49, 52, 48, 59, 62, 65, 71, 74, 82, 81, 84, 87, 93, 101, 104, 110, 106, 109, 120, 123, 126, 132, 135, 136, 142, 145, 148, 154, 162, 46.5, 45.5, 48.5, 51.5, 62.5, 65.5, 68.5, 74.5, 70.5, 78.5, 53, 59, 65, 74, 85, 84, 93, 99, 105, 119],
    [1, 1, 4, 10, 13, 21, 27, 23, 26, 32, 40, 43, 49, 52, 48, 59, 62, 65, 71, 74, 82, 81, 84, 87, 93, 101, 104, 110, 106, 109, 120, 123, 126, 132, 135, 136, 142, 145, 148, 154, 162, 46.5, 45.5, 48.5, 51.5, 62.5, 65.5, 68.5, 74.5, 70.5, 78.5, 53, 59, 65, 74, 85, 84, 93, 99, 105, 119],
    [63, 167, 439, 243, 112, -2, ["key 'k'", 'value v', 'finally']],
    [63, 168, 'key escaped', ['finally']],
    [63, 168, 439, 243, 112, 235, 155, 324, 657, 778, 361, 863, 435, 32, 815, 119, 783, 997, 888, 259, 290, 451, 1071, 728, 473, 921, 947, 277, 718, 563, 859, 945, 64, 168, 466, -2, ["key 'k'", 'value v', 'finally']],
    [63, 168, 439, 243, 112, 235, 155, 324, 657, 778, 361, 863, 435, 32, 815, 119, 783, 997, 888, 259, 290, 451, 1071, 728, 473, 921, 947, 277, 718, 563, 'key escaped', ['finally']],
    [63, ['finally'], 'stopped'],
    [63, 168, ['finally'], 'stopped'],
    [63, 168, 439, 243, 112, 235, 155, 324, 657, 778, 361, 863, 435, 32, 815, 119, 783, 997, 888, 259, 290, 451, 1071, 728, 473, 921, 947, 277, 718, 563, 859, 946, 64, 168, 466, 321, 165, 391, 234, 558, 764, ['finally'], 'stopped'],
    [63, 168, 439, 243, 112, 235, 155, 324, 657, 778, 361, ['finally']],
    [63, 168, 439, 243, 112, 235, 155, 324, 657, 778, 361, 863, ['finally']],
    ([175, 117, 195, 107], 798),
    ([195, 107, 215, 'zero'], 800),
    ([175, 117, 195, 107], 798),
    2073420,
    425157,
    [2.0062161545288113, 2.329638762506021, 2.8885512046318276],
    34175.14822209419,
    321502592,
    [3487595, 3462259],
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
