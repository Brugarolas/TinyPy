# XXH3-64 known answers, exposed as signed 64-bit Python integers.
assert hash('') == 0x2d06800538d394c2
assert hash('hello') == -7685981735718036227
assert hash(b'') == hash('')
assert hash(b'hello') == hash('hello')
assert hash('a\x00b') == hash(b'a\x00b')

# Exercise small-input branches and the long SIMD path through dict/set.
for n in [0, 1, 3, 4, 8, 9, 16, 17, 32, 64, 128, 129, 240, 241, 256, 1024, 4097]:
    s = 'x' * n
    b = bytes([120] * n)
    assert hash(s) == hash(b)
    assert {s: n}[('y' + s)[1:]] == n
    assert {b: n}[bytes([120] * n)] == n
    assert s in {s}
    assert b in {b}
    t = tuple(range(n))
    assert hash(t) == hash(tuple(list(t)))
    assert {t: n}[tuple(range(n))] == n

assert hash(()) == hash(b'')
assert hash((1, 2)) != hash((2, 1))
assert hash((1,)) != hash((1, 0))
assert {(True, 2): 'ok'}[(1, 2)] == 'ok'

try:
    hash((1, []))
    assert False
except TypeError:
    pass

# Numeric hashes and user-provided __hash__ remain part of the language API.
assert hash(42) == 42
assert hash(-42) == -42
assert hash(True) == 1
assert hash(False) == 0

class Key:
    def __init__(self, value):
        self.value = value
    def __hash__(self):
        return 7
    def __eq__(self, other):
        return isinstance(other, Key) and self.value == other.value
    def __ne__(self, other):
        return not self == other

assert hash(Key(1)) == 7
assert hash((Key(1),)) == hash((Key(2),))
assert {Key(i): i for i in range(50)}[Key(49)] == 49
assert {(Key(i),): i for i in range(50)}[(Key(49),)] == 49
obj = object()
assert hash(obj) == hash(obj)
assert {obj: 9}[obj] == 9
