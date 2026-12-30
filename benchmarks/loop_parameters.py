"""Loops over what their caller passes: factors, offsets, starting values and
range ends are arguments, so nothing about their size is known when a loop is
compiled, and a call runs long enough to leave native code and enter it again
(a poll every 32768 trips). Small arguments first, then ones past 2^30 and
past 2^40: each is still plain int64 arithmetic."""
import time


def scale(n, k, s):
    for x in range(n):
        s += x * k
    return s


def offset(n, k, s):
    for x in range(n):
        s += x + k
    return s


def mixed(n, k, j, s):
    for x in range(n):
        s ^= x * k + j
    return s


def hashed(n, k, s):
    for x in range(n):
        s = (s * 31 + x * k) % 1000003
    return s


def masked(n, k, s):
    for x in range(n):
        s = (s + x * k) & 0xFFFFFFFFFF
    return s


def window(n, base, k):
    s = 0
    for x in range(base, base + n):
        s ^= x * k
    return s


def grid(n, m, a, k):
    s = 0
    for i in range(a, a + n):
        for j in range(m):
            s ^= (i + j) * k + j
    return s


N = 2000000
t0 = time.perf_counter()
checks = []
for r in range(3):          # a different length each time: no call repeats another
    n = N + r
    half = n * (n - 1) // 2
    assert scale(n, 7, r) == r + 7 * half
    assert scale(n, 3, 2 ** 40) == 2 ** 40 + 3 * half
    assert offset(n, 7, r) == r + half + 7 * n
    assert offset(n, 2 ** 40, r) == r + half + 2 ** 40 * n
    checks.append(mixed(n, 7, 9, r))
    checks.append(mixed(n, 2 ** 40, 9, r))
    checks.append(mixed(n, 7, 2 ** 45, r))
    checks.append(hashed(n // 4, 7, r))
    checks.append(hashed(n // 4, 7, 2 ** 40 + r))
    checks.append(masked(n, 5, r))
    checks.append(window(n, r, 3))
    checks.append(window(n, 2 ** 30 - N // 2, 3))
    checks.append(window(n, 2 ** 40, 5))
    checks.append(grid(n // 100, 100, r, 3))
    checks.append(grid(n // 100, 100, 2 ** 30 - 9000, 3))
elapsed = time.perf_counter() - t0
assert checks == [
    7407872, 0, 15043968,
    270718, 66548, 104390350016,
    2526336, 2262144, 4391680,
    7232, 2147460096, 10786440,
    2199023255552000008, 35184375239169, 77169,
    873002, 104400350017, 2526339,
    3222225472, 5497572529536, 7232,
    2147460096, 7407899, 1099511627778,
    15043973, 883623, 679453,
    104410350023, 2526351, 2262147,
    4391685, 7232, 2147460096,
], checks
print(f"Time = {elapsed:.6f} s")
