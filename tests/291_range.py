# range with ints of any size (CPython's), and indexes and slices beyond
# 32 bits. A range beyond int64 keeps its ints apart and has an iterator of
# its own, which the interpreter's and the JIT's range loops do not take:
# the loops below run hot with both kinds.

def raises(f, kind, text=None):
    try:
        f()
    except kind as e:
        assert text is None or str(e) == text, (str(e), text)
        return
    assert False, 'expected ' + kind.__name__

B = 2 ** 64
M = 2 ** 63 - 1      # the largest int64
m = -2 ** 63         # the smallest

# Construction, attributes, repr.
r = range(B, B + 10, 3)
assert (r.start, r.stop, r.step) == (B, B + 10, 3)
assert repr(r) == 'range(18446744073709551616, 18446744073709551626, 3)'
assert repr(range(B)) == 'range(0, 18446744073709551616)'
assert repr(range(0, 10, B)) == 'range(0, 10, 18446744073709551616)'
assert repr(range(-B, B, -1)) == 'range(-18446744073709551616, 18446744073709551616, -1)'
raises(lambda: range(0, B, 0), ValueError, 'range() arg 3 must not be zero')
raises(lambda: range(B, 2.0), TypeError, "'float' object cannot be interpreted as an integer")
raises(lambda: range('a'), TypeError, "'str' object cannot be interpreted as an integer")
raises(lambda: range(), TypeError, 'range expected at least 1 argument, got 0')
raises(lambda: range(1, 2, 3, 4), TypeError, 'range expected at most 3 arguments, got 4')


class Index:
    def __init__(self, v):
        self.v = v

    def __index__(self):
        return self.v


assert list(range(Index(3))) == [0, 1, 2]
assert list(range(Index(B), Index(B + 2))) == [B, B + 1]
assert range(10)[Index(2):Index(8):Index(3)] == range(2, 8, 3)

# Values, both ways; across the ends of int64.
assert list(range(B, B + 3)) == [B, B + 1, B + 2]
assert list(range(M - 1, M + 3)) == [M - 1, M, M + 1, M + 2]
assert list(range(m - 2, m + 2)) == [m - 2, m - 1, m, m + 1]
assert list(range(0, 2 ** 70, 2 ** 68)) == [0, 2 ** 68, 2 ** 69, 3 * 2 ** 68]
assert list(range(2 ** 70, 0, -2 ** 68)) == [2 ** 70, 3 * 2 ** 68, 2 ** 69, 2 ** 68]
assert list(range(0, 10, B)) == [0]
assert list(range(10, 0, -B)) == [10]
assert list(range(B, 0)) == [] and list(range(0, B, -1)) == []
assert list(reversed(range(B, B + 3))) == [B + 2, B + 1, B]
assert list(reversed(range(0, 2 ** 70, 2 ** 68))) == [3 * 2 ** 68, 2 ** 69, 2 ** 68, 0]
assert list(reversed(range(B, 0))) == []
# int64 ranges whose reversed iterator would stop beyond int64
assert list(reversed(range(m, m + 3))) == [m + 2, m + 1, m]
assert list(reversed(range(M, M - 3, -1))) == [M - 2, M - 1, M]
assert list(reversed(range(m, m + 7, 3))) == [m + 6, m + 3, m]
assert list(reversed(range(M - 3, M))) == [M - 1, M - 2, M - 3]
it = iter(range(B, B + 2))
assert type(it).__name__ == 'longrange_iterator' and iter(it) is it
assert next(it) == B and next(it) == B + 1
raises(lambda: next(it), StopIteration)
assert type(iter(range(3))).__name__ == 'range_iterator'

# Length, truth, items.
assert len(range(B, B + 10, 3)) == 4
assert len(range(0, B, B // 2)) == 2
raises(lambda: len(range(B)), OverflowError, 'Python int too large to convert to C ssize_t')
raises(lambda: len(range(m, M)), OverflowError)          # 2**64 - 1 values of int64
raises(lambda: len(range(m, 0)), OverflowError)           # 2**63 values
assert len(range(m + 1, 0)) == M
assert bool(range(B)) and not bool(range(B, B)) and bool(range(m, M))
r = range(B)
assert r[0] == 0 and r[-1] == B - 1 and r[2 ** 63] == 2 ** 63 and r[-B] == 0
raises(lambda: r[B], IndexError, 'range object index out of range')
raises(lambda: r[-B - 1], IndexError)
r = range(m, M)
assert r[-1] == M - 1 and r[2 ** 63] == 0 and r[M] == -1
raises(lambda: r[2 ** 64 - 1], IndexError)
assert range(10)[-1] == 9
raises(lambda: range(10)[B], IndexError, 'range object index out of range')
raises(lambda: range(10)['a'], TypeError, 'range indices must be integers or slices, not str')

# Slices, with ints of any size on either side.
assert range(10)[2:2 ** 40] == range(2, 10)
assert range(10)[-2 ** 40:3] == range(0, 3)
assert range(10)[::2 ** 40] == range(0, 10, 2 ** 40)
assert list(range(10)[::2 ** 40]) == [0]
assert range(10)[::-1] == range(9, -1, -1)
assert range(10)[3:1:-1] == range(3, 1, -1)
assert range(B)[1:2 ** 63:3] == range(1, 2 ** 63, 3)
assert range(B, B + 100, 7)[::-2] == range(B + 98, B - 7, -14)
assert list(range(B, B + 100, 7)[::-2]) == list(range(B, B + 100, 7))[::-2]
assert range(B)[-5:] == range(B - 5, B)
raises(lambda: range(10)[::0], ValueError, 'slice step cannot be zero')
raises(lambda: range(10)[1.0:], TypeError, 'slice indices must be integers or None or have an __index__ method')

# Membership, index, count: ints by arithmetic, the rest by ==.
r = range(B, B + 100, 7)
assert B + 14 in r and B + 15 not in r and 0 not in r and B + 100 not in r
assert r.index(B + 98) == 14 and r.count(B + 98) == 1 and r.count(B + 1) == 0
raises(lambda: r.index(B + 1), ValueError, 'range.index(x): x not in range')
raises(lambda: range(5).index(7), ValueError, 'range.index(x): x not in range')
assert 3.0 in range(5) and 2.5 not in range(5) and 'a' not in range(5)
assert range(5).index(3.0) == 3 and range(5).count(3.0) == 1 and range(5).count('a') == 0
raises(lambda: range(5).index(3.5), ValueError, 'sequence.index(x): x not in sequence')
assert float(B + 14) in range(B, B + 20)
assert 2 ** 63 in range(B) and B not in range(B) and -1 not in range(B)
assert M - 1 in range(m, M) and M not in range(m, M) and range(m, M).index(0) == 2 ** 63
assert range(m, M).index(M - 1) == 2 ** 64 - 2

# Equality and hashing: ranges of the same values.
assert range(B, B + 10, 3) == range(B, B + 11, 3)
assert range(0, 3) != range(0, 3, B) and range(0, 1) == range(0, 1, B)
assert range(B, B) == range(0) == range(5, 2)
assert range(0, 3, 2) == range(0, 4, 2)
assert hash(range(5)) == hash(range(0, 5, 1))
assert hash(range(0)) == hash(range(3, 3)) == hash(range(B, 0))
assert hash(range(B, B + 10, 3)) == hash(range(B, B + 11, 3))
assert hash(range(7, 8)) == hash(range(7, 9, 5))
assert {range(5): 1}[range(0, 5)] == 1 and len({range(B), range(0, B, 1)}) == 1

# Patterns: a sequence pattern takes the length.
match range(B, B + 2):
    case [a, b]:
        assert (a, b) == (B, B + 1)
    case _:
        assert False
match range(3):
    case [x, *rest]:
        assert x == 0 and rest == [1, 2]


def huge_match():
    match range(B):
        case [a, b]:
            return 'two'
    return 'none'


raises(huge_match, OverflowError)


# Hot loops over both kinds, the same code (the range guard fails, then the
# region exits or the interpreter takes the generic iterator).
def total(start, n, step):
    s = 0
    for i in range(start, start + n * step, step):
        s += i - start
    return s


def total_ref(n, step):
    return step * n * (n - 1) // 2


for k in range(200):
    start = B + k if k % 3 == 0 else k
    step = (2 ** 65 if k % 5 == 0 else 3) * (-1 if k % 7 == 0 else 1)
    assert total(start, 50, step) == total_ref(50, step), (k, start, step)


def nested(base, n):
    s = 0
    for i in range(n):
        for j in range(base + i, base + i + n):
            s += j - base
    return s


for base in [5, B, 3, -B, M - 10, m, 7]:
    for _ in range(30):
        assert nested(base, 20) == 20 * 19 * 20 // 2 + 20 * 20 * 19 // 2, base


def backwards(start, n):
    out = []
    for i in reversed(range(start, start + n)):
        out.append(i - start)
    return out


for k in range(100):
    start = [B, m, M - 5, 3][k % 4]
    assert backwards(start, 6) == [5, 4, 3, 2, 1, 0], start


def ends(start, n):
    s = 0
    for i in range(start, start + n):
        s += 1
    return s


for k in range(100):
    assert ends([M - 3, m, B, 0][k % 4], 3) == 3

# Indexes and slices of the other sequences beyond 32 bits (they were read
# into an int: x[2**32] was x[0]).
x = list(range(10))
assert x[2:2 ** 40] == x[2:] and x[2:2 ** 32 + 1] == x[2:] and x[-2 ** 40:3] == [0, 1, 2]
assert x[::2 ** 40] == [0] and x[::2 ** 32] == [0] and x[::-2 ** 40] == [9]
assert x[2 ** 32:] == [] and x[2:2 ** 70] == x[2:] and x[-2 ** 70:2] == [0, 1]
assert x[::2 ** 70] == [0] and x[::-2 ** 70] == [9]
raises(lambda: x[2 ** 32], IndexError, 'list index out of range')
raises(lambda: x[-2 ** 32], IndexError, 'list index out of range')
raises(lambda: x[2 ** 70], IndexError, "cannot fit 'int' into an index-sized integer")
raises(lambda: x.pop(2 ** 32), IndexError)


def store(i):
    x[i] = 1


def delete(i):
    del x[i]


raises(lambda: store(2 ** 32), IndexError)
raises(lambda: store(2 ** 70), IndexError, "cannot fit 'int' into an index-sized integer")
raises(lambda: delete(2 ** 32), IndexError)
raises(lambda: delete(2 ** 70), IndexError, "cannot fit 'int' into an index-sized integer")
y = [1, 2, 3]
y.insert(2 ** 32, 'end')
y.insert(-2 ** 32, 'front')
assert y == ['front', 1, 2, 3, 'end']
raises(lambda: y.index(1, 2 ** 32), ValueError)
y[::2 ** 40] = ['first']
assert y == ['first', 1, 2, 3, 'end']
del y[1:2 ** 40:2 ** 40]
assert y == ['first', 2, 3, 'end']
t = tuple(range(10))
assert t[1:2 ** 32 + 2] == t[1:] and t[::2 ** 40] == (0,)
raises(lambda: t[2 ** 32], IndexError, 'tuple index out of range')
raises(lambda: t[2 ** 70], IndexError, "cannot fit 'int' into an index-sized integer")
s = 'abcdef'
assert s[1:2 ** 32 + 2] == 'bcdef' and s[::2 ** 40] == 'a' and s[::-2 ** 40] == 'f'
raises(lambda: s[2 ** 32], IndexError, 'string index out of range')
raises(lambda: s[2 ** 70], IndexError, "cannot fit 'int' into an index-sized integer")
b = b'abcdef'
assert b[1:2 ** 32 + 2] == b'bcdef' and b[::2 ** 40] == b'a'
raises(lambda: b[2 ** 32], IndexError)
raises(lambda: b[2 ** 70], IndexError, "cannot fit 'int' into an index-sized integer")
ba = bytearray(b'abcdef')
assert ba[1:2 ** 32 + 2] == bytearray(b'bcdef')
raises(lambda: ba[2 ** 32], IndexError)
raises(lambda: ba.pop(2 ** 32), IndexError)


def hot_index(seq, i):
    return seq[i]


for k in range(300):
    i = 2 ** 32 + 1 if k % 10 == 9 else 1
    if i == 1:
        assert hot_index(x, i) == 1
    else:
        raises(lambda: hot_index(x, i), IndexError)

print('ok')
