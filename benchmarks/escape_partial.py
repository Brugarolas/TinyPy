import time

saved = None


def calculate(n):
    global saved
    total = 0
    for i in range(n):
        p = (i, i + 1)
        if i & 1023 == 0:
            saved = p
        total += p[0] + p[1]
    return total


t0 = time.perf_counter()
assert calculate(2000000) == 4000000000000
assert saved == (1999872, 1999873)
print(f'Time = {time.perf_counter() - t0:.6f} s')
