"""The same division without a try: an if takes the handler's path on one trip in 1000 (the pair of try_raise_1k.py)."""
import time


def work(n):
    total = 0
    for i in range(n):
        d = i % 1000
        if d == 0:
            total -= 1
        else:
            total += 100000 // d
    return total


t0 = time.perf_counter()
assert work(20000000) == 14959140000
print(f"Time = {time.perf_counter() - t0:.6f} s")
