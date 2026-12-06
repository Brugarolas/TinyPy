# Loop regions that contain inner loops: values written by an inner loop stay
# in machine registers through phis at its header, inner backedges poll, and
# every exit from inside the inner loop (guard, overflow, poll, break, return)
# must show the interpreter exactly the unoptimized state.


def grid(n, m):
    acc = 0
    for i in range(n):
        j = 0
        while j < m:
            acc += i * j
            j += 1
    return acc


def grid_for(n, m):
    acc = 0
    for i in range(n):
        for j in range(m):
            acc += i - j
    return acc


def grid_reference(n, m):
    return sum([i for i in range(n)]) * sum([j for j in range(m)])


for n, m in [(0, 5), (5, 0), (3, 4), (30, 40), (200, 300)]:
    assert grid(n, m) == grid_reference(n, m)
    assert grid_for(n, m) == m * sum([i for i in range(n)]) - n * sum([j for j in range(m)])


# Floats mixed with the ints of both loops (int -> float views in registers).
def float_nest(n, m):
    s = 0.0
    i = 0
    while i < n:
        j = 0
        while j < m:
            s += i * 0.5 - j
            j += 1
        i += 1
    return s, i, j


def float_nest_reference(n, m):
    s = 0.0
    for i in range(n):
        for j in range(m):
            s += i * 0.5 - j
    return s


for n, m in [(1, 1), (10, 20), (300, 400)]:
    s, i, j = float_nest(n, m)
    assert s == float_nest_reference(n, m) and i == n and j == m


# An inner loop much longer than the fuel: polls exit from inside it, and the
# interpreter enters the compiled code again at the inner header.
def long_inner(n, m):
    total = 0
    for i in range(n):
        k = 0
        while k < m:
            total += k & 7
            k += 1
    return total


assert long_inner(3, 100000) == 3 * sum([k & 7 for k in range(100000)])


# Overflow in the inner loop: the interpreter resumes with the carried values.
def powers(n, m, base):
    out = 0
    x = 1
    for i in range(n):
        j = 0
        x = 1
        while j < m:
            x = x * base
            j += 1
        out += x & 0xFFFF
    return out, x


def powers_reference(n, m, base):
    out = 0
    x = 1
    values = [base]
    for i in range(n):
        x = 1
        for j in range(m):
            x = x * values[0]   # a subscript keeps this loop out of regions
        out += x & 0xFFFF
    return out, x


assert powers(5, 10, 3) == powers_reference(5, 10, 3)
assert powers(4, 80, 7) == powers_reference(4, 80, 7)


# A type change inside the inner loop leaves the region with its state.
def becomes_float(n, m, k):
    total = 0
    for i in range(n):
        j = 0
        while j < m:
            total += j
            if i * m + j == k:
                total = total + 0.5
            j += 1
    return total


assert becomes_float(10, 10, 55) == 10 * 45 + 0.5
assert becomes_float(40, 300, 9000) == 40 * sum([j for j in range(300)]) + 0.5


# break / continue in the inner loop, and a return from inside it.
def search(n, m, target):
    found = -1
    skipped = 0
    for i in range(n):
        j = 0
        while j < m:
            j += 1
            if (i + j) % 3 == 0:
                skipped += 1
                continue
            if i * j == target:
                found = i * 1000 + j
                break
        if found >= 0:
            break
    return found, skipped


def search_reference(n, m, target):
    found = -1
    skipped = 0
    for i in range(n):
        for j in range(1, m + 1):
            if (i + j) % 3 == 0:
                skipped += 1
                continue
            if i * j == target:
                found = i * 1000 + j
                break
        if found >= 0:
            break
    return found, skipped


for args in [(10, 10, 20), (50, 60, 2900), (20, 20, -1)]:
    assert search(*args) == search_reference(*args)


def first_pair(n, m, target):
    for i in range(n):
        j = 0
        while j < m:
            if i + j == target:
                return i, j
            j += 1
    return -1, -1


assert first_pair(10, 10, 12) == (3, 9)
assert first_pair(100, 100, 1000) == (-1, -1)


# Values written in the inner loop and read only after the outer loop.
def last_values(n, m):
    a = -1
    b = -1.0
    for i in range(n):
        j = 0
        while j < m:
            a = i + j
            b = a * 0.25
            j += 1
    return a, b


assert last_values(0, 5) == (-1, -1.0)
assert last_values(7, 0) == (-1, -1.0)
assert last_values(7, 9) == (14, 3.5)
assert last_values(300, 300) == (598, 149.5)


# Inner loops over lists and tuples.
def weighted(rows):
    total = 0
    for i in range(len(rows)):
        for v in rows[i]:
            total += v * (i + 1)
    return total


rows = [[1, 2, 3], (4, 5), [], [6]]
for _ in range(200):
    assert weighted(rows) == 1 + 2 + 3 + 2 * (4 + 5) + 4 * 6
