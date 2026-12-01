"""Mixed float/int arithmetic, including division and immediate operands."""
import time


def integrate(n, step):
    position = 0.0
    velocity = 1.0
    for i in range(n):
        velocity = (velocity + step) * 0.5 + 1
        position += velocity / 2.0
    return position


t0 = time.perf_counter()
result = integrate(3000000, 0.5)
assert abs(result - 3749999.25) < 0.0001
print(f"Time = {time.perf_counter() - t0:.6f} s")
