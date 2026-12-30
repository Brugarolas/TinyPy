"""A generator with an inner loop of 300 trips between yields (the pair: the same loops in a function)."""
import time


def chunks(n, m):
    for i in range(n):
        s = 0
        for j in range(m):
            s += (i ^ j) & 7
        yield s


def work(n, m):
    total = 0
    for s in chunks(n, m):
        total += s
    return total


t0 = time.perf_counter()
assert work(80000, 300) == 84000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
