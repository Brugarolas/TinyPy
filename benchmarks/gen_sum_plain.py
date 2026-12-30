"""The same sum in a loop, without a generator expression (the pair of gen_sum.py)."""
import time


def work(n):
    for k in range(5):
        s = 0
        for x in range(n):
            s += x * x
    return s


t0 = time.perf_counter()
assert work(3000000) == 8999995500000500000
print(f"Time = {time.perf_counter() - t0:.6f} s")
