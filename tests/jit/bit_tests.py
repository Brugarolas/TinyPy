# Bit tests, masks and bit fields in native regions: `x & 1`, `x % 4 == 0`,
# `(x >> k) & 0xff`, `x < 0` (AArch64: TBZ / TBNZ, TST, UBFX). Each must
# give Python's result, negative numbers and the top bits included; the
# expected sums come from CPython.

def single_bits(xs):
    s = 0
    for x in xs:
        if x & 1:
            s += 1
        if x & 2 == 0:
            pass
        if (x & 2) == 0:
            s += 10
        if x & 4611686018427387904:  # bit 62
            s += 100
        if (x & -9223372036854775807 - 1) != 0:  # bit 63
            s += 1000
    return s


def masks(xs):
    s = 0
    for x in xs:
        if x & 6:
            s += 1
        if (x & 0xff00) == 0:
            s += 10
        if x & -16:
            s += 100
    return s


def pow2_mods(xs):
    s = 0
    for x in xs:
        if x % 2 == 0:
            s += 1
        if x % 2 != 0:
            s += 10
        if x % 8 == 0:
            s += 100
        if x % 4:
            s += 1000
    return s


def fields(xs):
    s = 0
    for x in xs:
        s += (x >> 3) & 15
        s += (x >> 60) & 15
        s += (x >> 56) & 255
        s += (x >> 0) & 1
        s += (x >> 63) & 1
        s += (x >> 8) & 0xffffff
    return s


def signs(xs):
    s = 0
    for x in xs:
        if x < 0:
            s += 1
        if x >= 0:
            s += 10
        if 0 > x:
            s += 100
        if (x >> 1) - 3 < 0:  # no overflow: TinyPy ints are 64 bits
            s += 1000
    return s


def reused(xs):
    s = 0
    for x in xs:
        t = x & 3
        if t == 0:
            s += 1
        s += t
        u = x >> 2
        s += u & 7
        s += u
    return s


values = [0, 1, 2, 3, 4, 7, 8, 255, 256, 0xff00, 0x10000, -1, -2, -3, -4, -8, -255, -256,
          4611686018427387904, 9223372036854775807, -9223372036854775807 - 1, -4611686018427387905,
          123456789, -987654321, 0x5a5a5a5a5a5a5a5a]

for _ in range(20):
    assert single_bits(values) == 11261
    assert masks(values) == 1924
    assert pow2_mods(values) == 15024
    assert fields(values) == 170321220
    assert signs(values) == 16160
    assert reused(values) == 1627653888640708572
