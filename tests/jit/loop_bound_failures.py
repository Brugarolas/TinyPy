"""A region drops the overflow checks of a loop's arithmetic by taking an int
to be small, checked once on the way in: an int read there (INT_BOUND), the
values of the loop's range (RANGE_BOUND). The check may fail: the int is large
for good reasons, or the loop itself has made it so by its next entry (the
poll leaves every 32768 trips, and the entry reads what the loop left). An
entry that fails every time is given up, and with it the loop's native code
for the rest of the run: so no bound goes on a value the loop takes out of it
or proves nothing with (jit_opt_integer_ranges), and one that fails asks for
the code without such bounds (TinyJitCode::small_due).

Each case is a program of its own, run in a process of its own with
TINYPY_JIT_STATS=1: what it prints must be what CPython prints, no entry may
have been given up, and the code must have been compiled again as often as
the case says (a bound was there and failed) and no more (none was there to
fail). The cases also run here, by exec, for their values alone."""

CASES = [
    # (name, compiled again without a bound that failed, source)
    ('accumulator', 0, '''
def mul(n, k, s):
    for x in range(n):
        s += x * k
    return s

def add(n, k, s):
    for x in range(n):
        s += x + k
    return s

def swapped(n, k, s):
    for x in range(n):
        s += k * x
    return s

def through(n, k, s):
    for x in range(n):
        y = x * k
        s += y
    return s

def main():
    out = []
    for f in (mul, add, swapped, through):
        for r in range(3):                 # the sum passes 2^30 between two polls
            out.append(f(100000 + r, 7, 0))
        out.append(f(40000, 3, 2 ** 40))   # and starts past it
        out.append(f(70000, -5, -2 ** 35))
        out.append(f(100000, 0, 0))
    return out
'''),
    ('factor under the bound', 0, '''
def work(n, k, s):
    for x in range(n):
        s ^= x * k
    return s

def main():
    out = []
    for k in (7, 2 ** 24, 2 ** 27 + 1, 2 ** 30 - 1, -2 ** 30, -2 ** 29, 5):
        out.append(work(100000, k, 1))     # every one fits the widest bound: none fails
    return out
'''),
    ('large factor', 1, '''
def work(n, k, s):
    for x in range(n):
        s ^= x * k
    return s

def main():
    out = []
    for r in range(4):                     # 2^40 from the first call on
        out.append(work(100000 + r, 2 ** 40, r))
    out.append(work(3000, -2 ** 40, 1))
    out.append(work(100000, 7, 0))
    return out
'''),
    ('large factor later', 1, '''
def work(n, k, s):
    for x in range(n):
        s ^= x * k
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(100000 + r, 7 + r, 0))
    for k in (2 ** 30 - 1, -2 ** 30, 2 ** 30, 2 ** 40, 2 ** 30 - 1, 3):
        out.append(work(50000, k, 1))      # the last two that fit pass, 2^30 does not
        out.append(work(5, k, 1))
    return out
'''),
    ('masked accumulator', 0, '''
def wide(n, k, s):
    for x in range(n):
        s = (s + x * k) & 0xFFFFFFFFFF     # kept under 2^40: over any bound
    return s

def narrow(n, k, s):
    for x in range(n):
        s = (s + x * k) & 0x3FFFFFF        # kept under 2^26: a bound of 2^30 holds
    return s

def main():
    out = []
    for f in (wide, narrow):
        for r in range(4):
            out.append(f(100000 + r, 5, r))
    return out
'''),
    ('accumulator masked under the bound', 1, '''
def work(n, k, s):
    for x in range(n):
        s = (s + x * k) & 0x3FFFFFF        # the sum cannot overflow once s is known small
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(100000 + r, 5, r))
    out.append(work(100000, 5, 2 ** 40 + 3))   # its bound was there: it fails
    out.append(work(100000, 3, 1))
    return out
'''),
    ('accumulator the loop keeps small', 1, '''
def work(n, k, s):
    for x in range(n):
        s = (s * 31 + x * k) % 1000003     # s * 31 cannot overflow once s is known small
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(100000 + r, 7, r))
    out.append(work(100000, 7, 2 ** 40 + 1))   # its bound was there: it fails
    out.append(work(100000, 9, 12))
    return out
'''),
    ('factor of what nothing bounds', 0, '''
XS = [3, 1, 4, 1, 5, 9, 2, 6]

def work(xs, n, k, k2):
    s = 0
    t = 0
    for x in range(n):
        s ^= x * k
        t ^= xs[x & 7] * k2                # an item of a list: a bound on k2 would prove nothing
    return s, t

def main():
    out = []
    for r in range(3):
        out.append(work(XS, 100000 + r, 7, 3))
    out.append(work(XS, 100000, 7, 2 ** 40))
    out.append(work(XS, 100000, 9, -2 ** 50))
    return out
'''),
    ('large range', 2, '''
def work(n, base, s):
    for x in range(base, base + n):
        s ^= x * 3
    return s

def down(n, base, s):
    for x in range(base + n, base, -1):
        s ^= x * 3
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(100000 + r, r, 0))
    out.append(work(100000, 2 ** 40, 0))
    out.append(work(100000, 2 ** 30 - 50000, 0))   # the values cross 2^30 half way
    out.append(work(100000, 7, 0))
    for r in range(3):                              # down, large from the first call on
        out.append(down(100000 + r, 2 ** 40, 0))
    return out
'''),
    ('range below zero later', 1, '''
def work(n, base, s):
    for x in range(base, base + n):
        s ^= x * 3
    return s

def main():
    out = []
    for r in range(3):                     # compiled while it counts up from 5: bounded to [0, 2^k)
        out.append(work(100000 + r, 5, 0))
    out.append(work(100000, -2000000, 0))
    out.append(work(100000, -50000, 0))
    out.append(work(100000, 5, 0))
    return out
'''),
    ('a range from zero, then from below it, then large', 2, '''
def work(n, base, s):
    for x in range(base, base + n):
        s ^= x * 3
    return s

def main():
    out = []
    for r in range(3):                     # compiled while it counts up from 5: bounded to [0, 2^k)
        out.append(work(100000 + r, 5, 0))
    out.append(work(100000, -50000, 0))    # below zero: bounded on both sides from here on, not unbounded
    out.append(work(100000, 5, 0))
    out.append(work(100000, 2 ** 40, 0))   # which is what the large values then find there, and fail
    out.append(work(100000, 5, 0))
    return out
'''),
    ('outer variable past the bound', 1, '''
def work(n, a, m):
    s = 0
    t = 0.5
    for i in range(a, a + n):
        for j in range(m):                 # i is bounded on the way into this loop
            s ^= (i + j) * (j + 1)
            t += j * 0.5
    return s, t

def main():
    out = []
    for r in range(3):
        out.append(work(2000 + r, 0, 100))
    out.append(work(3000, 2 ** 30 - 1500, 100))    # past 2^30 after 1500 inner loops, s and t pending
    out.append(work(300, 2 ** 40, 50))
    out.append(work(2000, 5, 100))
    return out
'''),
    ('a factor, then the range', 2, '''
def work(n, base, k, s):
    for x in range(base, base + n):
        s ^= x * k + (x & 3)
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(100000 + r, 0, 7, 0))
    out.append(work(100000, 0, 2 ** 31, 0))        # the factor's bound fails: the range keeps its own
    out.append(work(100000, 2 ** 31, 2, 0))        # then the range's
    out.append(work(100000, 3, 5, 0))
    out.append(work(100000, 0, 2 ** 31, 0))        # neither is there to fail again
    out.append(work(100000, 2 ** 31, 2 ** 31, 0))
    return out
'''),
    ('an index check fails afterwards', 2, '''
XS = list(range(50000))

def work(xs, n, k, stop):
    s = 0
    for j in range(n):
        if j == stop:
            break
        s ^= xs[j] + j * k                 # j * k cannot overflow once k is known small
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(XS, 50000 - r, 7, -1))
    out.append(work(XS, 50000, 2 ** 40, -1))       # the factor's bound fails
    out.append(work(XS, 50010, 3, 49990))          # then the indexes' (the range ends past the list)
    out.append(work(XS, 50000, 2 ** 40, -1))       # the code made then has no bound on the factor either
    out.append(work(XS, 50000, 5, -1))
    return out
'''),
    ('an index check failed before', 2, '''
XS = list(range(50000))

def work(xs, n, k, stop):
    s = 0
    for j in range(n):
        if j == stop:
            break
        s ^= xs[j] + j * k
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(XS, 50000 - r, 7, -1))
    out.append(work(XS, 50010, 3, 49990))          # the indexes' check fails
    out.append(work(XS, 50000, 2 ** 40, -1))       # then the factor's bound
    out.append(work(XS, 50010, 3, 49990))          # the code made then checks every index
    out.append(work(XS, 50000, 2 ** 40, -1))
    return out
'''),
    ('a callee spliced into its caller', 2, '''
def work(n, k, s):
    for x in range(n):
        s ^= x * k
    return s

def calls(times, n, k):
    s = 0
    for i in range(times):
        s = work(n, k, s) + i              # work's loop is part of this loop's region
    return s

def main():
    out = [calls(3000, 60, 7)]
    out.append(work(100000, 2 ** 40, 1))   # work's own code has the bound, and calls' has its copy:
    out.append(calls(200, 0, 2 ** 40))     # each is compiled again when its own fails
    out.append(calls(3000, 60, 2 ** 40))
    out.append(work(100000, 2 ** 40, 1))
    out.append(calls(3000, 60, 9))
    return out
'''),
    ('while its code is running', 1, '''
def work(depth, n, k):
    s = 0
    if depth:
        s = work(depth - 1, 200000, 2 ** 40)       # called by this code's own native activation
    for x in range(n):
        s ^= x * k
    return s

def main():
    out = []
    for r in range(3):
        out.append(work(0, 100000 + r, 7))
    out.append(work(1, 100000, 7))
    out.append(work(2, 100000, 5))
    out.append(work(0, 100000, 9))
    return out
'''),
]


# What main() of each case returns under CPython 3.15.3.
EXPECTED = {
    'accumulator': [34999650000, 35000350000, 35001050007, 1101911567776, -46609563368, 0, 5000650000, 5000750007, 5000850015, 1100311727776, -31910123368, 4999950000, 34999650000, 35000350000, 35001050007, 1101911567776, -46609563368, 0, 34999650000, 35000350000, 35001050007, 1101911567776, -46609563368, 0],
    'factor under the bound': [964705, 1, 1, 107374182300001, -107374182399999, -53687091199999, 340801],
    'large factor': [0, 109951162777600001, 1099511627778, 109954461312483331, -3298534883327999, 964704],
    'large factor later': [964704, 800000, 802569, 53687091150001, 1, -53687091199999, 1, 1, 4294967297, 1, 4398046511105, 53687091150001, 1, 216561, 1],
    'masked accumulator': [24999750000, 25000250001, 25000750007, 25001250018, 35252592, 35752593, 36252599, 36752610],
    'accumulator masked under the bound': [35252592, 35752593, 36252599, 35252595, 34573329],
    'accumulator the loop keeps small': [533985, 844210, 182888, 783153, 403698],
    'factor of what nothing bounds': [(964704, 0), (267776, 9), (964711, 10), (964704, 0), (802560, 0)],
    'large range': [233120, 233123, 233135, 233120, 166560, 466240, 466240, 3298535116451, 466245],
    'range below zero later': [466240, 233135, 466269, 952224, 166560, 466240],
    'a range from zero, then from below it, then large': [466240, 233135, 466269, 166560, 466240, 233120, 466240],
    'outer variable past the bound': [(81616, 4950000.5), (203096, 4952475.5), (117124, 4954950.5), (107374257304, 7425000.5), (19080, 183750.5), (201648, 4950000.5)],
    'a factor, then the range': [400896, 831584, 400904, 0, 200000, 177248, 0, 0],
    'an index check fails afterwards': [0, 399992, 8, 0, 4, 0, 433120],
    'an index check failed before': [0, 399992, 8, 4, 0, 4, 0],
    'a callee spliced into its caller': [4497596, 1, 19900, 4498500, 1, 4496324],
    'while its code is running': [964704, 267776, 964711, 964704, 340800, 802560],
}


for name, again, source in CASES:
    case = {}
    exec(source, case)
    got = case['main']()
    assert got == EXPECTED[name], (name, got)

try:
    import os
except ImportError:
    os = None
import sys

if os is not None and sys.executable != '':
    child, out, err = 'loop_bound_failures_child.py', 'loop_bound_failures_child.out', 'loop_bound_failures_child.err'
    for name, again, source in CASES:
        with open(child, 'w') as f:
            f.write(source + '\nprint(main())\n')
        if sys.platform == 'win32':
            cmd = '"set TINYPY_JIT_STATS=1&& "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err + '"'
        else:
            cmd = 'TINYPY_JIT_STATS=1 "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err
        code = os.system(cmd)
        with open(out, 'r') as f:
            printed = f.read()
        with open(err, 'r') as f:
            report = f.read()
        for path in (child, out, err):
            os.remove(path)
        assert code == 0, (name, report)
        assert printed.strip() == repr(EXPECTED[name]), (name, printed)
        if '] compiled=' not in report:
            continue    # a build without the JIT prints nothing
        stats = {}
        for word in ('compiled=' + report.split('] compiled=')[1].split('\n')[0]).split():
            key, value = word.split('=')
            stats[key] = int(value)
        if stats['compiled'] == 0:
            continue    # nor does a mode that keeps native code out compile anything
        assert stats['disabled_entries'] == 0, (name, report)
        assert stats['bound_recompiles'] == again, (name, report)

print('ok')
