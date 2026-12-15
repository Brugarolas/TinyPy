import gc


def unpack(value):
    first, *middle, last = value
    return first + sum(middle) + last


def fixed(value):
    [a, [b, c]] = value
    return a + b + c


def classify(value):
    match value:
        case [first, *middle, last] if first >= 0:
            return first + sum(middle) + last
        case {'pair': (a, b), **rest}:
            return a + b + len(rest)
        case _:
            return -1


def hot():
    result = 0
    for i in range(200):
        result += unpack([i, 1, 2, 3])
        result += fixed((i, (1, 2)))
        result += classify([i, 1, 2])
        result += classify({'pair': [i, 1], 'extra': 2})
    return result


assert hot() == 82400
assert unpack((1, 2)) == 3
assert unpack(range(5)) == 10
assert fixed([1, [2, 3]]) == 6
assert classify({'pair': [3, 4]}) == 7
assert classify([1]) == -1
assert classify('abc') == -1
assert classify([-1, 2]) == -1


def stream():
    for i in range(5):
        gc.collect()
        yield i


assert unpack(stream()) == 10
assert classify(stream()) == -1
try:
    unpack([1])
    assert False
except ValueError:
    pass
assert hot() == 82400
