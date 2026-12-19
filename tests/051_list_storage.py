import gc
import math
import json
import pickle


def types(values):
    return [type(value) for value in values]


def iterate(values):
    for value in values:
        yield value


for source in ([False, True, False], [1, 2, 3], [1.0, -0.0, 3.5]):
    kind = type(source[0])
    values = source.copy()
    assert values == source and types(values) == [kind] * 3
    assert values[::-1] == list(reversed(source))
    assert values[1:] == source[1:]
    assert values + source == source * 2
    assert 3 * values == source * 3
    assert list(iter(values)) == source
    assert tuple(values) == tuple(source)
    assert values.count(source[0]) == source.count(source[0])
    assert values.index(source[1]) == source.index(source[1])
    assert source[0] in values
    values.extend(values)
    assert values == source * 2
    values.reverse()
    assert values == list(reversed(source * 2))
    values.insert(1, source[0])
    assert values.pop(1) == source[0]
    del values[1:3]
    assert values == list(reversed(source * 2))[:1] + list(reversed(source * 2))[3:]
    values = source.copy()
    values.sort(key=int)
    assert values == sorted(source, key=int)
    values.sort(key=lambda value: -int(value), reverse=True)
    assert values == sorted(source, key=int)
    values.extend(tuple(source))
    assert types(values) == [kind] * 6
    assert pickle.loads(pickle.dumps(values)) == values
    assert json.loads(json.dumps(values)) == values
    gc.collect()
    values.append(None)
    assert values[:-1] == sorted(source, key=int) + source
    assert types(values[:-1]) == [kind] * 6
    values[-1] = values
    gc.collect()
    assert values[-1] is values
    values.pop()
    values.clear()
    values.append('new type')
    assert values == ['new type']

for values in ([1, True], [1, 2.0], [False, 0.0], [3.0, 4]):
    expected_types = types(values)
    assert types(values.copy()) == expected_types
    assert types(values * 3) == expected_types * 3
    assert types(list(iterate(values))) == expected_types

limits = [-9223372036854775807 - 1, 9223372036854775807, 9007199254740993]
assert list(iter(limits)) == limits
assert limits.copy() == limits
assert types(limits) == [int, int, int]
floats = [-0.0, 0.0, float('inf'), -float('inf'), float('nan'), 5e-324]
for values in (floats.copy(), floats[:], list(iter(floats)), floats * 2):
    assert math.copysign(1.0, values[0]) == -1.0
    assert math.copysign(1.0, values[1]) == 1.0
    assert values[2] == float('inf') and values[3] == -float('inf')
    assert math.isnan(values[4]) and values[5] == 5e-324


def hot(values, replacement):
    result = 0
    for i in range(3000):
        index = i % len(values)
        value = values[index]
        values[index] = value
        result += bool(value)
        if i == 1500:
            # Change representation after the compiled loop is hot.
            values.append(None)
            values.pop()
        if i == 2200:
            # Empty lists can select another primitive storage format.
            values.clear()
            values.extend(replacement)
    return result


assert hot([False, True], [0, 1]) == 1500
assert hot([0, 1], [0.0, 1.0]) == 1500
assert hot([0.0, 1.0], [False, True]) == 1500


class Box:
    def __init__(self, value):
        self.values = [value] * 8

    def get(self, index):
        return self.values[index]

    def put(self, index, value):
        self.values[index] = value


def fields(box, value):
    total = 0
    for i in range(4000):
        index = i % 8
        box.put(index, value)
        total += bool(box.get(index))
        if i == 2000:
            box.values.append(None)
            box.values.pop()
    return total


assert fields(Box(True), True) == 4000
assert fields(Box(1), 1) == 4000
assert fields(Box(1.0), 1.0) == 4000

sorting = [3, 1, 2]
modified = False


def mutating_key(value):
    global modified
    if not modified:
        sorting.append(None)
        modified = True
    gc.collect()
    return value


try:
    sorting.sort(key=mutating_key)
    assert False
except ValueError:
    pass
assert sorting == [1, 2, 3]


def collecting_key(value):
    gc.collect()
    return value


sorting = [3.0, 1.0, 2.0]
sorting.sort(key=collecting_key)
assert sorting == [1.0, 2.0, 3.0]
print('compact list semantics: ok')
