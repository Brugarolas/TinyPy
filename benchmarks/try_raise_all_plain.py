"""The same division without a try: an if takes the handler's path on every trip (the pair of try_raise_all.py)."""
import time


def work(n):
    total = 0
    for i in range(n):
        d = i & 0
        if d == 0:
            total -= 1
        else:
            total += 100000 // d
    return total


t0 = time.perf_counter()
assert work(1200000) == -1200000
print(f"Time = {time.perf_counter() - t0:.6f} s")
