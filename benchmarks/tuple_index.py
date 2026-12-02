import time


def scan(values, n):
    result = 0
    for i in range(n):
        result += values[i & 255]
    return result


values = tuple(range(256))
t0 = time.perf_counter()
assert scan(values, 2560000) == 326400000
print(f'Time = {time.perf_counter() - t0:.6f} s')
