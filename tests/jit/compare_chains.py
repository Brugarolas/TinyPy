# Chains of int comparisons in native regions (`a < b and c < d`, `x == 1 or
# x == 5`): the JIT folds the compare-branch blocks into one condition
# (CCMP on AArch64). Every shape must branch exactly as Python does; the
# expected sums come from CPython.

def and2(n, a, b):
    s = 0
    for i in range(n):
        if i > a and i < b:
            s += i
    return s


def or2(n):
    s = 0
    for i in range(n):
        if i % 7 == 1 or i % 7 == 5:
            s += i
    return s


def and3(n, lo, hi):
    s = 0
    for i in range(n):
        if i >= lo and i != 50 and i <= hi:
            s += 1
    return s


def or3(n):
    s = 0
    for i in range(n):
        if i == 3 or i == 30 or i == 300:
            s += i
    return s


def mixed(n, limit):
    s = 0
    for i in range(n):
        if (i < 10 or i > limit) and i % 2 == 0:
            s += i
        elif i == 20 or i == 21:
            s -= 1
    return s


def negated(n):
    s = 0
    for i in range(n):
        if not (i > 5 and i < 90) or i == 40:
            s += i
    return s


def const_left(n, k):
    s = 0
    for i in range(n):
        if 10 < i and 2 * k > i:
            s += i
    return s


def two_vars(n):
    s = 0
    j = n
    for i in range(n):
        j -= 1
        if i < j and j - i > 10:
            s += 1
        if i == j or i + 1 == j:
            s += 100
    return s


def edges(n):
    big = 9223372036854775807
    small = -9223372036854775807 - 1
    s = 0
    for i in range(n):
        v = i - 50
        if v != small and v < big and v >= -31 and v <= 31:
            s += v
        if v == -1 or v == 31 or v == -32:
            s += 1000
    return s


def while_chain(n):
    i = 0
    s = 0
    while i < n and s < 1000000:
        if i % 3 == 0 and i % 5 == 0:
            s += i
        i += 1
    return s, i


for _ in range(3):
    assert and2(200, 20, 120) == 6930
    assert or2(500) == 35714
    assert and3(200, 10, 150) == 140
    assert or3(400) == 333
    assert mixed(300, 250) == 6618
    assert negated(100) == 1000
    assert const_left(100, 30) == 1715
    assert two_vars(100) == 145
    assert edges(120) == 3000
    assert while_chain(100000) == (1001925, 5476)
