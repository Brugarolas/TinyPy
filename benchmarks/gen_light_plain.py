"""The same values summed in the loop that makes them, without a generator (the pair of gen_light.py)."""
import time


def work(n):
    total = 0
    for i in range(n):
        total += i * 2
    return total


t0 = time.perf_counter()
assert work(15000000) == 224999985000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
