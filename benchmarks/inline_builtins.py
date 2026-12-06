"""Small methods called in hot loops: builtins (len/abs/min/max/range), `is`,
`for` loops and list writes inside the called methods."""
import time


class Buffer:
    def __init__(self, n):
        self.items = [0] * n
        self.last = None

    def clamp(self, v, lo, hi):
        return max(lo, min(v, hi))

    def spread(self, a, b):
        return abs(a - b)

    def size(self):
        return len(self.items)

    def has_last(self):
        return self.last is not None

    def total(self):
        s = 0
        for v in self.items:
            s += v
        return s

    def fill(self, base):
        for i in range(len(self.items)):
            self.items[i] = base + i
        self.last = base
        return self.items[-1]


def run(buf, n):
    t = 0
    for k in range(n):
        t += buf.clamp(k % 50 - 10, 0, 30) + buf.spread(k, 25) + buf.size()
        if buf.has_last():
            t += 1
        if k % 4 == 0:
            t += buf.fill(k) + buf.total()
    return t


def reference(n, size):
    t = 0
    items = [0] * size
    last = None
    for k in range(n):
        t += max(0, min(k % 50 - 10, 30)) + abs(k - 25) + size
        if last is not None:
            t += 1
        if k % 4 == 0:
            for i in range(size):
                items[i] = k + i
            last = k
            t += items[-1] + sum(items)
    return t


expected = reference(200000, 8)
t0 = time.perf_counter()
assert run(Buffer(8), 200000) == expected
print(f"Time = {time.perf_counter() - t0:.6f} s")
