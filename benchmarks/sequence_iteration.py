import time


def total(values):
    result = 0
    for x in values:
        result += x
    return result


def total_tuple(values):
    result = 0
    for x in values:
        result += x
    return result


values = list(range(10000))
immutable = tuple(values)
t0 = time.perf_counter()
for i in range(500):
    assert total(values) == 49995000
    assert total_tuple(immutable) == 49995000
print(f"Time = {time.perf_counter() - t0:.6f} s")
