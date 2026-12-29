"""An outer loop's int read by an inner range loop's arithmetic (i + j - 1,
ij * (ij - 1)), as in spectral-norm's Av: a region bounds it once on the way
into the inner loop (INT_BOUND, jit_opt_integer_ranges) and drops the
overflow checks of that arithmetic. A value past the bound leaves to the
interpreter, which gets the exact result (an int that does not fit in 64 bits
is a bigint). The first call of each function is large: the region is made
while its inner loop runs (a side entry at the inner header), as in Av."""


def ints(y, start, count, n):
    for i in range(start, start + count):
        a = 0
        for j in range(1, n + 1):
            ij = i + j - 1
            a = a + ij * (ij - 1) + i
        y[i - start] = a


def ints_ref(start, count, n):
    out = []
    i = start
    while i < start + count:
        a = 0
        j = 1
        while j <= n:
            ij = i + j - 1
            a = a + ij * (ij - 1) + i
            j += 1
        out.append(a)
        i += 1
    return out


def check(start, count, n):
    y = [0] * count
    ints(y, start, count, n)
    want = ints_ref(start, count, n)
    assert y == want, (start, count, n)


check(1, 300, 300)                   # small: the region is made for these
check(1, 5, 3)
check(1, 4, 0)
# Just past the bound first: a bound that let them through would let the
# arithmetic wrap (once the bound has failed often enough, the region is made
# again without it, and nothing later would tell).
for start in [3 * 2 ** 31, 2 ** 31 + 17, 2 ** 32 + 5, 2 ** 33 - 100]:
    check(start, 4, 60)
for start in [2 ** 29, 2 ** 30 - 3, 2 ** 30, 2 ** 30 + 1,   # around the bound
              2 ** 40, -2 ** 40, 2 ** 41 + 3,              # past it, fits in 64 bits
              2 ** 31 + 17, 3 * 2 ** 31,                   # the product needs 64 bits
              2 ** 32 + 5, 2 ** 33,                        # and more: a bigint
              3037000497,                                  # sqrt(2^63) on either side
              2 ** 62, -2 ** 62, 2 ** 63 - 8, -2 ** 63,    # i + j itself overflows (the range's ends fit)
              -1, -2 ** 30, -2 ** 30 - 1, -2 ** 31]:       # negative ones
    check(start, 4, 60)
for k in range(30):                  # in and out of the bound, call after call
    check(5 if k % 2 else 2 ** 45, 3, 40)
check(1, 300, 300)


# A of spectral-norm with floats on top: the result must be the same bit for
# bit (nothing is reordered).
def av(x, y, start, n):
    for i in range(start, start + n):
        a = 0.0
        for j in range(1, n + 1):
            ij = i + j - 1
            a = a + x[j] * (1.0 / (ij * (ij - 1) * 0.5 + i))
        y[i - start] = a


def av_ref(x, start, n):
    out = []
    i = start
    while i < start + n:
        a = 0.0
        j = 1
        while j <= n:
            ij = i + j - 1
            a = a + x[j] * (1.0 / (ij * (ij - 1) * 0.5 + i))
            j += 1
        out.append(a)
        i += 1
    return out


x = [1.0 / (k + 1) for k in range(401)]
for start in [1, 2 ** 20, 2 ** 31, 2 ** 40, 1]:
    for n in [400, 17]:
        y = [0.0] * n
        av(x, y, start, n)
        assert y == av_ref(x, start, n), (start, n)

print('ok')
