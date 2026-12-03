"""Integer sign changes interleaved with arithmetic in a hot loop."""
import time


def oscillate(n):
    x, y = 1, 2
    total = 0
    for i in range(n):
        x = -x + 3
        y = -y + 5
        total += x + y
    return total


t0 = time.perf_counter()
assert oscillate(3000000) == 12000000
print(f"Time = {time.perf_counter() - t0:.6f} s")
