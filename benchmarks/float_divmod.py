"""Float floor/mod in a hot loop, including mixed numeric operands."""
import time


def run(n):
    total = 0.0
    for i in range(n):
        x = i + 0.5
        total += x // 3.5 + x % 3.5
    return total


t0 = time.perf_counter()
result = run(1000000)
assert result > 0.0
print(f"Time = {time.perf_counter() - t0:.6f} s")

