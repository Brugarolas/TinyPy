"""Focused interpreter benchmark for repeated loop-invariant scalar loads."""
import time


def run(n):
    x, y = 0, 0
    for i in range(n):
        x = x + 1000
        y = y + 1000
    return x, y


n = 1000001
start = time.time()
assert run(n) == (1000 * n, 1000 * n)
print(time.time() - start)
