import time


def add(a, b):
    return a + b


class Counter:
    def increment(self, value):
        return value + 1


def calculate(n, counter):
    total = 0
    for i in range(n):
        total = add(total, i)
        total = counter.increment(total)
    return total


t0 = time.perf_counter()
assert calculate(3000000, Counter()) == 4500001500000
print(f"Time = {time.perf_counter() - t0:.6f} s")
