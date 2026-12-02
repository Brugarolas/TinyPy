import time


def calculate(n):
    total = 0
    for i in range(n):
        p = [i, 1]
        p[0] = i + 2
        p[-1] = 3
        total += p[0] + p[1]
    return total


t0 = time.perf_counter()
assert calculate(2000000) == 2000009000000
print(f'Time = {time.perf_counter() - t0:.6f} s')
