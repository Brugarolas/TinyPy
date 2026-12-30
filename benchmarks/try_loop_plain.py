"""The same integer loop without the try (the pair of try_loop.py)."""
import time


def work(n):
    total = 0
    for i in range(n):
        total += (i * 7) % 13 + (i >> 3)
    return total


t0 = time.perf_counter()
assert work(30000000) == 56250164999992
print(f"Time = {time.perf_counter() - t0:.6f} s")
