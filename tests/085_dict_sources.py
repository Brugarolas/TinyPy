# dict(...) and dict.update(...) take a mapping or any iterable of pairs, and
# keywords as further items. Runs unchanged on CPython.

def raises(call, exc):
    try:
        call()
    except exc:
        return True
    return False

def pairs(n):
    for i in range(n):
        yield i, i * i


# ---- dict(source)
src = {'a': 1, 'b': 2}
copy = dict(src)
assert copy == src and copy is not src
copy['c'] = 3
assert 'c' not in src

assert dict([('a', 1), ('b', 2)]) == src
assert dict((('a', 1), ('b', 2))) == src
assert dict([['a', 1], ['b', 2]]) == src
assert dict(zip('ab', [1, 2])) == src
assert dict(pairs(3)) == {0: 0, 1: 1, 2: 4}
assert dict((k, k * 2) for k in range(3)) == {0: 0, 1: 2, 2: 4}
assert dict(src.items()) == src
assert dict(enumerate('xy')) == {0: 'x', 1: 'y'}
assert dict(map(lambda k: (k, len(k)), ['a', 'bb'])) == {'a': 1, 'bb': 2}
assert dict(['ab', 'cd']) == {'a': 'b', 'c': 'd'}
assert dict([]) == {} and dict({}) == {} and dict() == {}
assert list(dict([(3, 0), (1, 0), (2, 0), (3, 9)]).items()) == [(3, 9), (1, 0), (2, 0)]

# ---- keywords are items, set after the positional source
assert dict(a=1, b=2) == src
assert dict(src, c=3) == {'a': 1, 'b': 2, 'c': 3}
assert dict(src, a=9) == {'a': 9, 'b': 2}
assert dict([('a', 1)], b=2) == src
assert dict(pairs(2), k='v') == {0: 0, 1: 1, 'k': 'v'}
assert dict(**src) == src
assert dict(**src, c=3) == {'a': 1, 'b': 2, 'c': 3}
assert dict(src, **{'z': 0}) == {'a': 1, 'b': 2, 'z': 0}
assert list(dict(src, c=3, a=0)) == ['a', 'b', 'c']
assert src == {'a': 1, 'b': 2}

assert raises(lambda: dict(5), TypeError)
assert raises(lambda: dict([1, 2]), TypeError)
assert raises(lambda: dict([(1, 2, 3)]), ValueError)
assert raises(lambda: dict([(1,)]), ValueError)
assert raises(lambda: dict(src, src), TypeError)


# ---- update
d = {'a': 1}
d.update({'b': 2})
d.update([('c', 3)])
d.update(pairs(2))
d.update(e=5, a=0)
d.update({'f': 6}, g=7)
d.update(zip('hi', (8, 9)))
d.update()
assert d == {'a': 0, 'b': 2, 'c': 3, 0: 0, 1: 1, 'e': 5, 'f': 6, 'g': 7, 'h': 8, 'i': 9}
d.update(d)
assert len(d) == 10
assert d.update(x=1) is None
assert raises(lambda: d.update(5), TypeError)
assert raises(lambda: d.update([(1, 2, 3)]), ValueError)
assert raises(lambda: d.update({}, {}), TypeError)


# ---- classes derived from dict
class Named(dict):
    pass

assert Named(a=1) == {'a': 1}
assert Named(src, c=3) == {'a': 1, 'b': 2, 'c': 3}
assert Named(pairs(2)) == {0: 0, 1: 1}
assert isinstance(Named(a=1), Named)

# a Python __init__ gets the keywords (the native __new__ takes none)
class Config(dict):
    def __init__(self, name, debug=False, **options):
        super().__init__(**options)
        self.name = name
        self['debug'] = debug

c = Config('main', level=3)
assert c.name == 'main' and c == {'level': 3, 'debug': False}
c = Config(name='test', debug=True)
assert c.name == 'test' and c == {'debug': True}
assert raises(lambda: Config(), TypeError)
assert raises(lambda: Config('a', 'b', 'c'), TypeError)

class Record(dict):
    def __init__(self, *, key, value=None):
        self[key] = value

assert Record(key='k') == {'k': None}
assert Record(value=1, key='k') == {'k': 1}
assert raises(lambda: Record('k'), TypeError)
assert raises(lambda: Record(value=1), TypeError)

class Seeded(dict):
    def __init__(self, source=(), **extra):
        super().__init__(source, **extra)
        self.update(seeded=True)

assert Seeded() == {'seeded': True}
assert Seeded([('a', 1)], b=2) == {'a': 1, 'b': 2, 'seeded': True}


# ---- compiled callers
def hot():
    total = 0
    for i in range(2000):
        total += len(dict(src, i=i)) + len(dict(pairs(2))) + dict(a=i)['a']
    return total
assert hot() == sum(3 + 2 + i for i in range(2000))

print('ok')
