"""A generator with almost no work per yield (the pair: the loop in the consumer)."""
import time


def evens(n):
    for i in range(n):
        yield i * 2


def work(n):
    total = 0
    for x in evens(n):
        total += x
    return total


t0 = time.perf_counter()
assert work(15000000) == 224999985000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
