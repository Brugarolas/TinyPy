"""An integer loop inside a try that never raises (the pair: the loop alone)."""
import time


def work(n):
    total = 0
    try:
        for i in range(n):
            total += (i * 7) % 13 + (i >> 3)
    except ZeroDivisionError:
        total = -1
    return total


t0 = time.perf_counter()
assert work(30000000) == 56250164999992
print(f"Time = {time.perf_counter() - t0:.6f} s")
