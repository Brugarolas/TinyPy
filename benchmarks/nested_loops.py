"""Nested numeric loops: int and float accumulators carried through inner loops."""
import time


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


def float_nest(n, m):
    s = 0.0
    i = 0
    while i < n:
        j = 0
        while j < m:
            s += i * 0.5 - j
            j += 1
        i += 1
    return s


t0 = time.perf_counter()
for _ in range(5):
    assert grid(600, 700) == (599 * 600 // 2) * (699 * 700 // 2)
    assert grid_for(600, 700) == 700 * (599 * 600 // 2) - 600 * (699 * 700 // 2)
    assert float_nest(600, 700) == 700 * 0.5 * (599 * 600 // 2) - 600 * (699 * 700 // 2)
print(f"Time = {time.perf_counter() - t0:.6f} s")
