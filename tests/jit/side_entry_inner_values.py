"""A region entered at a side entry inside nested loops (the interpreter jumps
into an inner loop's header when it gets hot, or after a call it runs) comes
round to the outer loops' headers without what came before them on the way
in: a value read before an inner loop (a parameter, a local computed outside
it, a list's item) was never computed on that path. Each such header takes
the value round the loop through a phi (region_enter_inner), whose inputs
must be of its type (region_phi_input: a raw-carried item once gave the phi
its header word). Before, the code read a register nothing had written on
that path: wrong sums, loops that did not end. Every function is called
first with sizes large enough that the region is made while an inner loop
runs, then again; the values are CPython's."""

def tri(n, m):
    s = 0.0
    for k in range(n):
        for i in range(m):
            for j in range(i + 1, m):
                s += 1.5
    return s, k, i, j


def ints(n, m):
    s = 0
    for k in range(n):
        for i in range(m):
            for j in range(i + 1, m):
                s += j - i
    return s


# A local computed before the middle loop and an item of a list read there
# (len() runs in the interpreter: a side entry after it), used by the
# innermost loop and by the middle loop after it.
def locals_before(n, m, xs):
    s = 0
    for k in range(n):
        lim = m - k % 3
        w = xs[k % len(xs)]
        for i in range(lim):
            for j in range(i, lim):
                s += w + j
            s += lim
    return s


def item_only(n, m, xs):
    s = 0
    for k in range(n):
        w = xs[k % len(xs)]
        for i in range(m):
            for j in range(i, m):
                s += w
    return s


# The same with while loops inside.
def locals_while(n, m, xs):
    s = 0
    for k in range(n):
        lim = m - k % 3
        w = xs[k % len(xs)]
        i = 0
        while i < lim:
            j = i
            while j < lim:
                s += w + j
                j += 1
            s += lim
            i += 1
    return s


def four(n, m):
    s = 0
    for a in range(n):
        for b in range(m):
            for c in range(b, m):
                for d in range(c, m):
                    s += a + d
    return s


XS = [7, 1, 4, 1, 5]
EXPECTED = [
    ('tri(1, 30)', (652.5, 0, 29, 29)),
    ('ints(1, 30)', 4495),
    ('tri(2, 30)', (1305.0, 1, 29, 29)),
    ('ints(2, 30)', 8990),
    ('tri(1, 100)', (7425.0, 0, 99, 99)),
    ('ints(1, 100)', 166650),
    ('tri(3, 10)', (202.5, 2, 9, 9)),
    ('ints(3, 10)', 495),
    ('tri(1, 64)', (3024.0, 0, 63, 63)),
    ('ints(1, 64)', 43680),
    ('tri(5, 7)', (157.5, 4, 6, 6)),
    ('ints(5, 7)', 280),
    ('locals_before(4, 60, XS)', 314717),
    ('item_only(4, 60, XS)', 23790),
    ('locals_while(4, 60, XS)', 314717),
    ('locals_before(7, 25, XS)', 44742),
    ('item_only(7, 25, XS)', 8450),
    ('locals_while(7, 25, XS)', 44742),
    ('locals_before(2, 3, XS)', 68),
    ('item_only(2, 3, XS)', 48),
    ('locals_while(2, 3, XS)', 68),
    ('locals_before(4, 60, XS)', 314717),
    ('item_only(4, 60, XS)', 23790),
    ('locals_while(4, 60, XS)', 314717),
    ('four(1, 40)', 335790),
    ('four(2, 25)', 108225),
    ('four(3, 6)', 798),
]
for call, want in EXPECTED:
    got = eval(call)
    assert got == want, (call, got, want)

print('ok')
