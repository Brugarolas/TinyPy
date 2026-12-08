"""JIT dict key, value and fused items iteration."""
import time


size = 100000
data = {i: i + 1 for i in range(size)}
key_total = size * (size - 1) // 2
value_total = size * (size + 1) // 2


def sum_keys():
    total = 0
    for key in data:
        total += key
    return total


def sum_values():
    total = 0
    for value in data.values():
        total += value
    return total


def sum_items():
    total = 0
    for key, value in data.items():
        total += key + value
    return total


for _ in range(12):
    assert sum_keys() == key_total
    assert sum_values() == value_total
    assert sum_items() == key_total + value_total

t0 = time.perf_counter()
for _ in range(20):
    assert sum_keys() == key_total
    assert sum_values() == value_total
    assert sum_items() == key_total + value_total
print(f"Time = {time.perf_counter() - t0:.6f} s")
