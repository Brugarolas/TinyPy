"""Focused interpreter benchmark for cross-block scalar replacement."""
import time


def run(n):
    a, b = 1, 2
    flag = True
    for i in range(n):
        a, b = (b, a) if flag else [a, b]
        flag = not flag
    return a, b


n = 1000001
start = time.time()
assert run(n) == (2, 1)
print(time.time() - start)
