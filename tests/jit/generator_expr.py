# Existing native callers must resume correctly around lazy generator creation
# and consumption, and captured bindings remain live across hot outer loops.
def build(values):
    factor = 2
    result = (factor * x for x in values if x % 2 == 0)
    for i in range(600):
        factor = i
    return result


for _ in range(12):
    assert list(build(range(10))) == [0, 1198, 2396, 3594, 4792]


def consume(n):
    total = 0
    for x in (value * value for value in range(n)):
        total += x
    return total


for _ in range(12):
    assert consume(1000) == 332833500


def short_circuit(values):
    return any(value > 2 for value in values)


for _ in range(100):
    assert short_circuit([0, 1, 2]) is False
    assert short_circuit([0, 3, 0]) is True
try:
    short_circuit(None)
    assert False
except TypeError:
    pass
assert short_circuit([9]) is True


def loop_factories(n):
    results = []
    for value in range(n):
        results.append((value + x for x in range(2)))
    return results


for _ in range(6):
    results = loop_factories(200)
    assert [list(item) for item in results] == [[199, 200]] * 200


# A generator error after warmup must not leave the caller's exception state
# or a pending finally return in flight.
def checked(values, log):
    try:
        return sum(10 // value for value in values)
    finally:
        log.append('done')


log = []
for _ in range(12):
    assert checked([1, 2, 5], log) == 17
try:
    checked([1, 0], log)
    assert False
except ZeroDivisionError:
    pass
assert log == ['done'] * 13
print('generator expressions in hot code: ok')
