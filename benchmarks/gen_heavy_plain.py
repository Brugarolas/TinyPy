"""The same loops in a function, without a generator (the pair of gen_heavy.py)."""
import time


def work(n, m):
    total = 0
    for i in range(n):
        s = 0
        for j in range(m):
            s += (i ^ j) & 7
        total += s
    return total


t0 = time.perf_counter()
assert work(80000, 300) == 84000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
