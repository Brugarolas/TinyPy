"""try/except inside the loop: raises on every trip (the pair: the same test with an if)."""
import time


def work(n):
    total = 0
    for i in range(n):
        d = i & 0
        try:
            total += 100000 // d
        except ZeroDivisionError:
            total -= 1
    return total


t0 = time.perf_counter()
assert work(1200000) == -1200000
print(f"Time = {time.perf_counter() - t0:.6f} s")
