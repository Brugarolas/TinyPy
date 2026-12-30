"""The same division without a try: an if tests the divisor (never zero) (the pair of try_body.py)."""
import time


def work(n):
    total = 0
    for i in range(n):
        d = i % 1000 + 1
        if d == 0:
            total -= 1
        else:
            total += 100000 // d
    return total


t0 = time.perf_counter()
assert work(20000000) == 14961160000
print(f"Time = {time.perf_counter() - t0:.6f} s")
