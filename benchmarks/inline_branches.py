import time


def piecewise(x, y):
    z = x + 3
    if z < y:
        z = z * 2
    else:
        z = z - y
    if z >= 10:
        return z + y
    return z - 1


def calculate(n):
    result = 0
    for i in range(n):
        result += piecewise(i & 255, 64)
    return result


t0 = time.perf_counter()
assert calculate(2560000) == 385450000
print(f'Time = {time.perf_counter() - t0:.6f} s')
