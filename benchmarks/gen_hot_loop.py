"""A generator whose hot loop has no yield inside (the pair: the same loop in a function)."""
import time


def sums(n):
    for k in range(3):
        total = 0
        for i in range(n):
            total += (i * 7) % 13 + (i >> 3)
        yield total


def work(n):
    return sum(sums(n))


t0 = time.perf_counter()
assert work(8000000) == 12000131999976
print(f"Time = {time.perf_counter() - t0:.6f} s")
