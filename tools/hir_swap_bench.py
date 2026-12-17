import time

def swap_loop(n):
    a, b = 1, 2
    for i in range(n):
        a, b = b, a
    return a, b

start = time.time()
assert swap_loop(1000001) == (2, 1)
print(time.time() - start)
