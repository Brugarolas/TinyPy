# Repetition of bytes and bytearray (CPython's values), and a bool as the count of a str or a list.
assert b'ab' * 3 == b'ababab'
assert 3 * b'ab' == b'ababab'
assert b'ab' * 0 == b''
assert b'ab' * -2 == b''
assert b'' * 5 == b''
assert b'ab' * 1 == b'ab'
assert b'ab' * True == b'ab'
assert False * b'ab' == b''
assert type(b'ab' * 2) is bytes
assert len(b'\x00\xff' * 1000) == 2000
assert (b'\x00\xff' * 1000)[1998:] == b'\x00\xff'

n = 4
assert b'-' * n == b'----'
assert n * b'xy' == b'xyxyxyxy'

y = b'z'
y *= 2
assert y == b'zz' and type(y) is bytes

a = bytearray(b'ab')
assert a * 2 == bytearray(b'abab')
assert 2 * a == bytearray(b'abab')
assert type(a * 2) is bytearray
assert a * 0 == bytearray()
assert a * -1 == bytearray()
assert a * True == bytearray(b'ab')
assert a == bytearray(b'ab')            # the operand is left as it was
b = a * 3
b[0] = 120
assert a == bytearray(b'ab') and b == bytearray(b'xbabab')

x = bytearray(b'q')
same = x
x *= 3
assert x == bytearray(b'qqq') and same is x        # in place
x *= 1
assert x == bytearray(b'qqq')
x *= 0
assert x == bytearray() and same is x
x.extend(b'ok')
assert same == bytearray(b'ok')

for bad in (lambda: b'a' * 1.5, lambda: b'a' * 'x', lambda: b'a' * b'b', lambda: 1.5 * b'a', lambda: b'a' * None,
            lambda: bytearray(b'a') * 1.5, lambda: 'x' * bytearray(b'a'), lambda: bytearray(b'a') * bytearray(b'b')):
    try:
        bad()
        assert False, 'no TypeError'
    except TypeError:
        pass

def grow(buf):
    buf *= 2.5

try:
    grow(bytearray(b'a'))
    assert False, 'no TypeError'
except TypeError:
    pass

# a bool counts as 0 or 1 for the other sequences too
assert 'ab' * True == 'ab' and 'ab' * False == '' and True * 'ab' == 'ab'
assert [1, 2] * True == [1, 2] and [1, 2] * False == [] and True * [1, 2] == [1, 2]
assert (1, 2) * True == (1, 2) and (1, 2) * False == ()

# in a loop that gets compiled
def fill(k):
    out = []
    for i in range(k):
        out.append(b'ab' * (i % 4))
    return out

r = fill(200)
assert r[:5] == [b'', b'ab', b'abab', b'ababab', b''] and len(r) == 200 and r[199] == b'ababab'

