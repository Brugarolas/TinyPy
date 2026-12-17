import time


def truth_loop(n):
    total = 0
    for i in range(n):
        if True:
            total += i
        if False:
            total = -12345
    return total


start = time.time()
assert truth_loop(1000001) == 500000500000
print(time.time() - start)
