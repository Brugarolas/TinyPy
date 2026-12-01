import gc


def total(values):
    result = 0
    for x in values:
        result += x
    return result


def total_tuple(values):
    result = 0
    for x in values:
        result += x
    return result


for i in range(40):
    assert total(list(range(100))) == 4950
    assert total_tuple(tuple(range(100))) == 4950
assert total([]) == 0
assert total(()) == 0
assert total(range(100)) == 4950


def generate():
    for i in range(100):
        yield i


assert total(generate()) == 4950


def mutate(values):
    seen = []
    for x in values:
        seen.append(x)
        if x == 15:
            # Force reallocation after the iterator's native path is hot.
            values.extend(list(range(100, 1000)))
            gc.collect()
        if x == 110:
            values.clear()
    return seen


for i in range(40):
    assert mutate(list(range(20))) == list(range(20)) + list(range(100, 111))


def retain(values):
    out = []
    for x in values:
        gc.collect()
        out.append(x)
    return out


expected = [[i] for i in range(30)]
for i in range(20):
    assert retain(tuple(expected)) == expected
    assert retain(expected) == expected


def stop_early(it):
    n = 0
    for x in it:
        n += 1
        if n == 20:
            break
    return x


for i in range(30):
    it = iter(list(range(40)))
    assert stop_early(it) == 19
    assert next(it) == 20
    it = iter(tuple(range(40)))
    assert stop_early(it) == 19
    assert next(it) == 20
