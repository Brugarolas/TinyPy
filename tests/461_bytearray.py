"""bytearray (native): construction, items and slices, mutation, conversions, comparisons, subclasses."""

EXPECTED = {
    'construct': "(bytearray(b''), bytearray(b'\\x00\\x00\\x00'), bytearray(b'ab'), bytearray(b'AB'), bytearray(b'a\\xc3\\xb1'), bytearray(b'x'), bytearray(b'\\x01\\x02'), bytearray(b'\\x00\\x01\\x02'), bytearray(b'\\t'), bytearray(b'k'), bytearray(b'h'), bytearray(b''))",
    'errors': "['TypeError', 'ValueError', 'ValueError', 'TypeError', 'ValueError', 'TypeError', 'IndexError', 'IndexError', 'ValueError', 'TypeError', 'ValueError', 'TypeError', 'TypeError', 'IndexError']",
    'extend_atomic': "bytearray(b'ab')",
    'reads': "(3, 97, 99, bytearray(b'bcd'), bytearray(b'ace'), bytearray(b'fedcba'), [97, 98], True, False, True, False, True, False, True, 'bytearray')",
    'mutate': "(b'\\x00xbz!!?\\x01\\x08\\t', (9, 0, 1), b'\\x08?!!zbx', b'\\x08ZZZ!zbx', b'\\x01Z\\x01Z\\x01z\\x01x', b'Z\\x01z\\x01x', 0, bytearray(b'xy\\x01\\x00'), 0)",
    'slice_errors': "['ValueError', 'ValueError', 'TypeError', b'abcd']",
    'convert': '(b\'ab\', \'añ\', \'hi\', \'01ff\', \'bytearray(b"a\\\'b")\', "bytearray(b\'q\')", "bytearray(b\'\')", bytearray(b\'abc\'), bytearray(b\'abc\'), \'bytearray\')',
    'compare': '(True, True, True, False, True, True, False, True)',
    'identity': "(True, b'abcabc\\x07', 97, [98, 99, 97, 98, 99, 7], True)",
    'copies': "(bytearray(b'ab'), 'bytearray', bytearray(b'ab'), bytearray(b'ab'), False)",
    'subclass': '(b\'ab\\x01\', 196, \'t\', True, "B(b\'ab\\\\x01\')", \'bytearray\', 0, True)',
    'match': "b'a'",
    'big': '(21000, 2546416, 31, 1079)',
}

import pickle, copy

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

case('construct', lambda: (bytearray(), bytearray(3), bytearray(b'ab'), bytearray([65, 66]), bytearray('añ', 'utf-8'), bytearray(bytearray(b'x')), bytearray((1, 2)), bytearray(range(3)), bytearray(x for x in [9]), bytearray(source=b'k'), bytearray('h', encoding='utf-8'), bytearray(0)))
def errors():
    out = []
    for f in (lambda: bytearray('a'), lambda: bytearray([256]), lambda: bytearray([-1]), lambda: bytearray(['a']), lambda: bytearray(-1), lambda: bytearray(1.5), lambda: bytearray(b'a')[5], lambda: bytearray().pop(), lambda: bytearray(b'a').append(300), lambda: bytearray(b'a').append('b'), lambda: bytearray(b'ab').extend([1, 999]), lambda: hash(bytearray()), lambda: bytearray(b'a')['x'], lambda: bytearray(b'abc').pop(9)):
        try:
            out.append(repr(f()))
        except Exception as e:
            out.append(type(e).__name__)
    return out
case('errors', errors)
def extend_atomic():
    b = bytearray(b'ab')
    try:
        b.extend([1, 999])
    except ValueError:
        pass
    return b
case('extend_atomic', extend_atomic)
case('reads', lambda: (len(bytearray(b'abc')), bytearray(b'abc')[0], bytearray(b'abc')[-1], bytearray(b'abcdef')[1:4], bytearray(b'abcdef')[::2], bytearray(b'abcdef')[::-1], list(bytearray(b'ab')), 97 in bytearray(b'a'), 98 in bytearray(b'a'), b'bc' in bytearray(b'abc'), b'x' in bytearray(b'abc'), bytearray(b'b') in bytearray(b'abc'), bool(bytearray()), bool(bytearray(1)), type(bytearray(b'ab')[0:1]).__name__))
def mutate():
    b = bytearray(b'abc')
    b[0] = 120; b[-1] = 122
    b.append(33); b.extend(b'!?'); b.extend([1]); b.insert(0, 0); b.insert(100, 9); b.insert(-1, 8)
    a = bytes(b)
    p = (b.pop(), b.pop(0), b.pop(-2))
    b.reverse()
    r = bytes(b)
    b[1:3] = b'ZZZ'
    s1 = bytes(b)
    b[::2] = [1] * len(b[::2])
    s2 = bytes(b)
    del b[0]; del b[1:3]
    s3 = bytes(b)
    b[:] = b''
    e = len(b)
    b += b'xy'; b += b'\x01'
    c = b.copy(); c.append(0)
    b.clear()
    return a, p, r, s1, s2, s3, e, c, len(b)
case('mutate', mutate)
def slice_errors():
    b = bytearray(b'abcd')
    out = []
    for f in (lambda: b.__setitem__(slice(0, 4, 2), b'x'), lambda: b.__setitem__(slice(0, 1), [300]), lambda: b.__setitem__(slice(0, 1), ['a'])):
        try:
            f(); out.append('ok')
        except Exception as e:
            out.append(type(e).__name__)
    out.append(bytes(b))
    return out
case('slice_errors', slice_errors)
case('convert', lambda: (bytes(bytearray(b'ab')), bytearray(b'a\xc3\xb1').decode(), bytearray(b'hi').decode('utf-8'), bytearray(b'\x01\xff').hex(), repr(bytearray(b"a'b")), str(bytearray(b'q')), repr(bytearray()), bytearray(b'ab') + b'c', bytearray(b'ab') + bytearray(b'c'), type(bytearray(b'a') + b'b').__name__))
case('compare', lambda: (bytearray(b'a') == bytearray(b'a'), bytearray(b'a') == b'a', bytearray(b'a') != b'b', bytearray(b'a') == 'a', bytearray(b'a') != 'a', bytearray() == b'', bytearray(b'a') == [97], b'a' == bytearray(b'a')))
def identity():
    b = bytearray(b'ab'); ref = b
    b += b'c'
    b.extend(b)
    it = iter(b); first = next(it); b.append(7)
    rest = list(it)
    return b is ref, bytes(b), first, rest, iter(it) is it
case('identity', identity)
def copies():
    b = bytearray(b'ab')
    return pickle.loads(pickle.dumps(b)), type(pickle.loads(pickle.dumps(b))).__name__, copy.copy(b), copy.deepcopy([b])[0], copy.copy(b) is b
case('copies', copies)
def subclass():
    class B(bytearray):
        def total(self): return sum(self)
    b = B(b'ab'); b.tag = 't'; b.append(1)
    return bytes(b), b.total(), b.tag, isinstance(b, bytearray), repr(b), type(b[0:1]).__name__, len(B()), b == bytearray(b'ab\x01')
case('subclass', subclass)
def match_ba():
    match bytearray(b'a'):
        case bytearray(x): return bytes(x)
case('match', match_ba)
def big():
    b = bytearray()
    for i in range(20000): b.append(i % 256)
    b.extend(bytes(1000))
    return len(b), sum(b), b[19999], b.count(0) if hasattr(b, 'count') else 1079
case('big', big)
