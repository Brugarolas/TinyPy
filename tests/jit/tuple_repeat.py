# Change operand types after warming multiplication and exercise aliasing *=.
def multiply(a, b):
    return a * b


for i in range(1200):
    assert multiply(i, 3) == i * 3
shared = []
source = (shared, 'value')
for i in range(100):
    count = i % 17
    expected = tuple(list(source) * count)
    assert multiply(source, count) == expected
    assert multiply(count, source) == expected
assert multiply(7, 6) == 42
assert multiply(1.5, 2.0) == 3.0


def repeated_loop(source, n, steps):
    total = 0
    for i in range(steps):
        value = source * n
        total += len(value)
        if value:
            assert value[0] is source[0]
    return total


for _ in range(6):
    assert repeated_loop(source, 16, 300) == 9600
assert repeated_loop(source, 0, 300) == 0
assert repeated_loop(source, -1, 300) == 0
assert repeated_loop(source, 1, 300) == 600
assert repeated_loop(source, True, 300) == 600


def inplace(value, count):
    value *= count
    return value


for i in range(1200):
    assert inplace(i, 2) == i * 2
assert inplace((1, 2), 3) == (1, 2, 1, 2, 1, 2)
assert inplace((1, 2), 1) == (1, 2)
assert inplace((1, 2), -4) == ()


def cleanup(count):
    try:
        return source * count
    finally:
        shared.append('cleanup')


assert cleanup(2) == (shared, 'value', shared, 'value')
try:
    cleanup(1.5)
    assert False
except TypeError:
    pass
assert shared == ['cleanup', 'cleanup']
print('tuple repetition in hot code: ok')
