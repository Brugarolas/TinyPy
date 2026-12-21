
# test empty
assert JSON.stringify({}, indent=2) == '{}'
assert JSON.stringify([], indent=2) == '[]'
assert JSON.stringify(object().__dict__, indent=2) == '{}'

assert JSON.stringify([1, 2, [3, 4], 5], indent=2) == '[\n  1,\n  2,\n  [\n    3,\n    4\n  ],\n  5\n]'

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

assert JSON.stringify(a, indent=2) == '''{
  "a": 1,
  "b": 2,
  "c": null,
  "d": [
    1,
    2,
    3
  ],
  "e": {
    "a": 100,
    "b": 2.5,
    "c": null,
    "d": [
      142,
      2785,
      39767
    ]
  },
  "f": "This is a string",
  "g": [
    true,
    false,
    null
  ],
  "h": false
}'''
