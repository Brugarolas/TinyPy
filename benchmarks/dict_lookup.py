import time


def scan(d, n):
    result = 0
    for i in range(n):
        key = i & 255
        if key in d:
            result += d[key]
    return result


d = {i: i for i in range(256)}
t0 = time.perf_counter()
assert scan(d, 2560000) == 326400000
print(f'Time = {time.perf_counter() - t0:.6f} s')
