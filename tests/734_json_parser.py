
# containers, nesting, whitespace
assert JSON.parse('{}') == {}
assert JSON.parse('[]') == []
assert JSON.parse(' \n\t{ "a" : [ 1 , 2 , { "b" : null } ] }\r\n') == {'a': [1, 2, {'b': None}]}
assert JSON.parse('[[[[[]]]]]') == [[[[[]]]]]
assert JSON.parse('{"a": 1, "a": 2}') == {'a': 2}
d = JSON.parse('{"z": 1, "y": 2, "x": 3}')
assert list(d.keys()) == ['z', 'y', 'x']

# literals
assert JSON.parse('true') is True
assert JSON.parse('false') is False
assert JSON.parse('null') is None
nan = JSON.parse('NaN')
assert nan != nan
assert JSON.parse('Infinity') == float('inf')
assert JSON.parse('-Infinity') == float('-inf')

# numbers
assert JSON.parse('0') == 0
assert JSON.parse('-0') == 0
assert JSON.parse('123') == 123
assert JSON.parse('-123') == -123
assert type(JSON.parse('7')) is int
assert JSON.parse('1.5') == 1.5
assert JSON.parse('-1.5') == -1.5
assert type(JSON.parse('2.0')) is float
assert JSON.parse('1e3') == 1000.0
assert JSON.parse('1E3') == 1000.0
assert JSON.parse('2.5e-3') == 0.0025
assert JSON.parse('-2.5E+2') == -250.0
assert JSON.parse('9223372036854775807') == 9223372036854775807
assert JSON.parse('[0.1, 0.2, 0.30000000000000004]') == [0.1, 0.2, 0.30000000000000004]

# strings and escapes
assert JSON.parse('""') == ''
assert JSON.parse('"plain"') == 'plain'
assert JSON.parse('"a\\"b"') == 'a"b'
assert JSON.parse('"a\\\\b"') == 'a\\b'
assert JSON.parse('"a\\/b"') == 'a/b'
assert JSON.parse('"\\b\\f\\n\\r\\t"') == '\b\f\n\r\t'
assert JSON.parse('"\\u0041\\u00e9\\u4e2d"') == 'Aé中'
assert JSON.parse('"\\ud83d\\ude00"') == '😀'
assert JSON.parse('"café"') == 'café'
assert JSON.parse('["x", "\\n", "y"]') == ['x', '\n', 'y']

# round trips
data = {'1': [1, 2, 3] * 10, '2': [1.0, 2.5, -3.25], '3': ['abc', 'd"e', 'f\\g', 'h\ni'],
        '45': {'4': [True, False], '5': [None, None]}, 'empty': {}, 'nested': [[], {}, [[]]]}
assert JSON.parse(JSON.stringify(data)) == data
assert JSON.parse(JSON.stringify(data, indent=2)) == data

# malformed input still raises
for bad in ['{', '[1, 2', '{"a" 1}', '"unterminated', '', '[1,]x', 'tru']:
    try:
        JSON.parse(bad)
        exit(1)
    except Exception:
        pass

print('ok')
