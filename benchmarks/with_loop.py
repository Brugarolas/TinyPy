"""An integer loop inside a with (the pair: __enter__ and __exit__ called by hand)."""
import time


class Counter:
    def __init__(self):
        self.n = 0

    def __enter__(self):
        self.n += 1
        return self

    def __exit__(self, kind, value, tb):
        return False


def work(n):
    c = Counter()
    total = 0
    with c:
        for i in range(n):
            total += (i * 7) % 13 + (i >> 3)
    return total + c.n


t0 = time.perf_counter()
assert work(30000000) == 56250164999993
print(f"Time = {time.perf_counter() - t0:.6f} s")
