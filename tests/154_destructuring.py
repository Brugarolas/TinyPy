import gc


[a, (b, *middle, c)] = [1, (2, 3, 4, 5)]
assert (a, b, middle, c) == (1, 2, [3, 4], 5)
*head, last = range(4)
assert (head, last) == ([0, 1, 2], 3)
first, *tail = 'abc'
assert (first, tail) == ('a', ['b', 'c'])
*everything, = range(3)
assert everything == [0, 1, 2]
[*empty] = []
assert empty == []
[] = iter([])
first, *middle, last = [1, 2]
assert (first, middle, last) == (1, [], 2)

source = [[1], [2], [3]]
first, *rest = source
assert rest is not source
assert rest[0] is source[1]
gc.collect()
assert rest == [[2], [3]]

# Stores, including chained assignments and nested targets, are left-to-right.
a, a = 1, 2
assert a == 2
index = 0
values = [0, 0]
index, values[index] = 1, 42
assert values == [0, 42]
events = []


class Target:
    def __setitem__(self, index, value):
        gc.collect()
        events.append((index, value))


target = Target()
target[0], target[1] = target[2], target[3] = [10, 20]
assert events == [(0, 10), (1, 20), (2, 10), (3, 20)]
events.clear()
try:
    target[0], (a, b), target[1] = [10, [20], 30]
    assert False
except ValueError:
    pass
assert events == [(0, 10)]


def stream():
    for i in range(5):
        gc.collect()
        yield [i]


first, *middle, last = stream()
assert (first, middle, last) == ([0], [[1], [2], [3]], [4])
it = stream()
try:
    a, b = it
    assert False
except ValueError:
    pass
assert next(it) == [3]  # Fixed unpack reads only one item beyond its arity.


def broken():
    yield 1
    raise RuntimeError('iterator failed')


a = 'unchanged'
for operation in ['a, b = broken()', 'a, *b = broken()']:
    try:
        exec(operation)
        assert False
    except RuntimeError:
        pass
assert a == 'unchanged'

for operation in ['a, b = [1]', 'a, b = [1, 2, 3]', 'a, *b, c = [1]']:
    try:
        exec(operation)
        assert False
    except ValueError:
        pass
assert a == 'unchanged'
try:
    a, b = 42
    assert False
except TypeError:
    pass

rows = [[1, [2, 3, 4]], [5, [6, 7, 8]]]
result = []
for [a, (b, *c)] in rows:
    result.append((a, b, c))
assert result == [(1, 2, [3, 4]), (5, 6, [7, 8])]
assert [(a, b, c) for [a, (b, *c)] in rows] == result
assert [middle for first, *middle, last in [[1, 2], [3, 4, 5]]] == [[], [4]]

for code in [
    '*a = [1]', 'a, *b, *c = [1,2,3]', '[**a] = [{}]',
    'for *a in []: pass', '[a for a + 1 in []]',
    '[a for a, *b, *c in []]', '[a for (1) in []]',
]:
    try:
        exec(code)
        assert False, code
    except SyntaxError:
        pass
