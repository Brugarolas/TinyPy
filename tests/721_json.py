a = {
    'a': 1,
    'b': 2,
    'c': None,
    'd': [1, 2, 3],
    'e': {
        'a': 100,
        'b': 2.5,
        'c': None,
        'd': [142, 2785, 39767],
    },
    "f": 'This is a string',
    'g': [True, False, None],
    'h': False
}


assert JSON.parse("1") == 1
assert JSON.parse('"1"') == "1"
assert JSON.parse("0.0") == 0.0
assert JSON.parse("[1, 2]") == [1, 2]
assert JSON.parse("null") == None
assert JSON.parse("true") == True
assert JSON.parse("false") == False
assert JSON.parse("{}") == {}

# assert JSON.parse(b"false") == False

_j = JSON.stringify(a)
_a = JSON.parse(_j)

for k, v in a.items():
    assert (a[k] == _a[k]), f'{a[k]} != {_a[k]}'

for k, v in _a.items():
    assert (a[k] == _a[k]), f'{a[k]} != {_a[k]}'

b = [1, 2, True, None, False]

_j = JSON.stringify(b)
_b = JSON.parse(_j)

assert b == _b

c = 1.0
_j = JSON.stringify(c)
_c = JSON.parse(_j)
assert c == _c

assert JSON.stringify(9223372036854775807) == '9223372036854775807'
assert JSON.parse(JSON.stringify(0.1 + 0.2)) == 0.1 + 0.2

d = True
_j = JSON.stringify(d)
_d = JSON.parse(_j)
assert d == _d


assert repr((1,)) == '(1,)'
assert repr((1, 2, 3)) == '(1, 2, 3)'
assert repr(tuple()) == '()'
assert JSON.stringify((1,)) == '[1]'
assert JSON.stringify((1, 2, 3)) == '[1,2,3]'
assert JSON.stringify(tuple()) == '[]'

assert repr([]) == '[]'
assert repr([1, 2, 3]) == '[1, 2, 3]'
assert repr([1]) == '[1]'
assert JSON.stringify([]) == '[]'
assert JSON.stringify([1, 2, 3]) == '[1,2,3]'
assert JSON.stringify([1]) == '[1]'

try:
    JSON.stringify({1: 2})
    assert False
except TypeError:
    assert True

try:
    JSON.stringify(type)
    assert False
except TypeError:
    assert True


class A:
    def __init__(self, a, b):
        self.a = a
        self.b = b

a = A(1, ['2', False, None])
assert JSON.stringify(a.__dict__) in [
    '{"a":1,"b":["2",false,null]}',
    '{"b":["2",false,null],"a":1}',
]