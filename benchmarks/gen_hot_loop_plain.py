"""The same loop in a function, without a generator (the pair of gen_hot_loop.py)."""
import time


def sums(n):
    out = []
    for k in range(3):
        total = 0
        for i in range(n):
            total += (i * 7) % 13 + (i >> 3)
        out.append(total)
    return out


def work(n):
    return sum(sums(n))


t0 = time.perf_counter()
assert work(8000000) == 12000131999976
print(f"Time = {time.perf_counter() - t0:.6f} s")
