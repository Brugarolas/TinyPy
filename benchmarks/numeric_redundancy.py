"""Repeated scalar expressions with copies and identity operations."""
import time


def calculate(n, divisor):
    total = 0
    for i in range(n):
        a = i // divisor
        b = i // divisor
        c = a + b
        d = a + b
        total += (c + d) * 1 + 0
    return total


t0 = time.perf_counter()
assert calculate(3000000, 3) == 5999994000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
