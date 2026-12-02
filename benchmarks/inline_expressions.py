import time


def expression(x, y):
    a = x + y
    b = x - y
    c = a * b
    d = a + b
    e = c - d
    return e * 2


def calculate(n):
    result = 0
    for i in range(n):
        result += expression(i & 255, 2)
    return result


t0 = time.perf_counter()
assert calculate(2560000) == 109867520000
print(f'Time = {time.perf_counter() - t0:.6f} s')
