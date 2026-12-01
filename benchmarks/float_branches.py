import time


def reflect(n, step):
    x = 0.0
    hits = 0
    for i in range(n):
        x += step
        if x >= 100:
            step = -0.5
            hits += 1
        elif x <= 0:
            step = 0.5
            hits += 1
    return hits


t0 = time.perf_counter()
assert reflect(3000000, 0.5) == 15000
print(f"Time = {time.perf_counter() - t0:.6f} s")
