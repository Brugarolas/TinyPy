import time


class Field:
    def __get__(self, obj, owner):
        return obj._value

    def __set__(self, obj, value):
        obj._value = value


class Box:
    value = Field()

    def __init__(self):
        self._value = 0


def run(obj, n):
    total = 0
    for i in range(n):
        obj.value = i
        total += obj.value
    return total


obj = Box()
run(obj, 100)
start = time.perf_counter()
assert run(obj, 500000) == 124999750000
print(f"Time = {time.perf_counter() - start:.6f} s")
