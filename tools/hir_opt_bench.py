"""Focused interpreter benchmark for dead local stores and constant branches."""
import time


def run(n):
    total = 0
    for i in range(n):
        x = 11; x = 17; x = 19
        if not (0 if True else 1):
            total += x + i
    return total


n = 1000001
start = time.time()
assert run(n) == n * 19 + (n * (n - 1)) // 2
print(time.time() - start)
