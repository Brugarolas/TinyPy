import gc


# Repetition copies references and handles an incomplete final doubling.
for width in [0, 1, 2, 3, 7]:
    source = list(range(width))
    for count in [-7, 0, 1, 2, 3, 5, 17, 1001]:
        result = source * count
        assert len(result) == width * max(count, 0)
        for i in range(len(result)):
            assert result[i] == source[i % width]
        assert source == list(range(width))

assert [] * 9223372036854775807 == []
assert [1] * -9223372036854775807 == []
for count in [2147483648, 4294967296, 9223372036854775807]:
    try:
        result = [1, 2] * count
        assert False
    except ValueError:
        pass

shared = []
repeated = [shared] * 1001
shared.append(repeated)
gc.collect()
for item in repeated:
    assert item is shared
    assert item[0] is repeated

source = [[1], {'a': 2}, 'a string longer than sixteen bytes']
repeated = source * 17
gc.collect()
for i in range(len(repeated)):
    assert repeated[i] is source[i % 3]


# Empty dictionaries must own storage independently on first insertion,
# including copies, cleared dictionaries and subclass instances.
class Mapping(dict):
    pass


empty = [{}, dict(), {}.copy(), Mapping()]
for d in empty:
    d.clear()
    d.update({})
    assert list(d) == []
    assert list(d.values()) == []
    assert list(d.items()) == []
    assert d.get('missing', 42) == 42
    assert d.pop('missing', 42) == 42
    assert 'missing' not in d
    try:
        value = d['missing']
        assert False
    except KeyError:
        pass
    try:
        value = [] in d
        assert False
    except TypeError:
        pass

gc.collect()
for i in range(len(empty)):
    empty[i]['unique'] = i
    for j in range(len(empty)):
        assert empty[j] == ({'unique': j} if j <= i else {})

for d in empty:
    for i in range(100):
        d[i] = [i]
    for i in range(90):
        del d[i]
    gc.collect()
    copy = d.copy()
    d.clear()
    fresh = d.copy()
    fresh['fresh'] = 1
    assert d == {}
    assert copy[99] == [99]
    d.update({'new': 2})
    assert d == {'new': 2}


def iterate(d):
    result = 0
    for k in d:
        result += k
    for v in d.values():
        result += v
    for k, v in d.items():
        result += k + v
    return result


for i in range(40):
    assert iterate({1: 2, 3: 4}) == 20
    assert iterate({}) == 0
gc.collect()
