"""Repeated list appends and dictionary insertion/update in comprehensions."""
import time


def run(n):
    total = 0
    for i in range(n):
        xs = [j for j in range(2000)]
        mapping = {j % 1500: j for j in xs}
        total += len(xs) + len(mapping)
    return total


t0 = time.perf_counter()
assert run(500) == 1750000
print(f"Time = {time.perf_counter() - t0:.6f} s")
