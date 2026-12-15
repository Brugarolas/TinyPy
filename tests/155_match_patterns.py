import gc


def sequence(value):
    match value:
        case [1, [x, *middle], last] as whole if last > 0:
            return (x, middle, last, whole)
        case [first, *middle, last]:
            return (first, middle, last)
        case []:
            return 'empty'
        case _:
            return 'other'


for i in range(80):
    subject = [1, [2, 3, 4], 5]
    result = sequence(subject)
    assert result[:3] == (2, [3, 4], 5)
    assert result[3] is subject
    assert sequence((2, 3)) == (2, [], 3)
    assert sequence(range(4)) == (0, [1, 2], 3)
    assert sequence([]) == 'empty'
    assert sequence([9]) == 'other'
assert sequence('abc') == 'other'
assert sequence(iter([1, 2])) == 'other'
assert sequence(123) == 'other'
assert sequence({'a': 1}) == 'other'
assert sequence([1, [2, 3], 0]) == (1, [[2, 3]], 0)


def mapping(value):
    match value:
        case {'kind': 'point', 'position': (x, y), **rest} as whole:
            return (x, y, rest, whole)
        case {'kind': kind} if kind == 'other':
            return kind
        case {}:
            return 'mapping'
        case _:
            return 'other type'


for i in range(80):
    subject = {'kind': 'point', 'position': [3, 4], 'extra': [5]}
    result = mapping(subject)
    assert result[:3] == (3, 4, {'extra': [5]})
    assert result[3] is subject
    assert result[2] is not subject
    assert result[2]['extra'] is subject['extra']
    assert mapping({'kind': 'other'}) == 'other'
    assert mapping({'kind': 'point'}) == 'mapping'
    assert mapping({}) == 'mapping'
    assert mapping([]) == 'other type'

# Captures are committed only after the whole pattern matches.
x = 'unchanged'
match [1, 3]:
    case [x, 2]:
        assert False
    case _:
        pass
assert x == 'unchanged'

# A guard can use captures; a false guard tries the following case.
match [10]:
    case [x] if x < 0:
        assert False
    case [x] if x == 10:
        pass
    case _:
        assert False
assert x == 10
match 8:
    case _ if False:
        assert False
    case 8 if True:
        pass
    case _:
        assert False
match 9:
    case _ as captured:
        assert captured == 9

events = []


class Equal:
    def __eq__(self, other):
        gc.collect()
        events.append(other)
        return other == 42

    def __ne__(self, other):
        return not self == other


def equal_pattern(value):
    match value:
        case [42, rest]:
            return rest
        case _:
            return None


for i in range(40):
    assert equal_pattern([Equal(), [i]]) == [i]
assert events == [42] * 40


class Missing(dict):
    def __missing__(self, key):
        raise RuntimeError('must not call __missing__')


assert mapping(Missing()) == 'mapping'


def singleton(value):
    match value:
        case [True, None]:
            return True
        case _:
            return False


for i in range(40):
    assert singleton([True, None])
    assert not singleton([1, None])
    assert not singleton([False, None])

for code in [
    'match [1,2]:\n case [x,x]: pass',
    'match [1,2]:\n case [*x,*y]: pass',
    'match {}:\n case {**_}: pass',
    'match {}:\n case {**rest, "a": x}: pass',
    'match [1]:\n case [x] as x: pass',
    'match [1]:\n case [*(x,y)]: pass',
    'match {}:\n case {"a": x, "a": y}: pass',
    'match {}:\n case {1: x, True: y}: pass',
]:
    try:
        exec(code)
        assert False, code
    except SyntaxError:
        pass
