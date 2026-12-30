"""sum() over a generator expression (the pair: the same sum in a loop)."""
import time


def work(n):
    for k in range(5):
        s = sum(x * x for x in range(n))
    return s


t0 = time.perf_counter()
assert work(3000000) == 8999995500000500000
print(f"Time = {time.perf_counter() - t0:.6f} s")
