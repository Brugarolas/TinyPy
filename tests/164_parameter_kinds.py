# Parameter kinds: a default before *args, keyword-only parameters (after a
# bare `*` or after *args, with or without a default) and positional-only
# parameters (`/`). Runs unchanged on CPython.

def raises(call, exc=TypeError):
    try:
        call()
    except exc:
        return True
    return False


# a default before *args: positional values fill it, the rest go to the tuple
def f(a, b=1, *rest):
    return a, b, rest

assert f(1) == (1, 1, ())
assert f(1, 2) == (1, 2, ())
assert f(1, 2, 3, 4) == (1, 2, (3, 4))
assert f(1, b=5) == (1, 5, ())
assert f(b=5, a=0) == (0, 5, ())
assert f(*range(5)) == (0, 1, (2, 3, 4))
assert raises(lambda: f(1, 2, 3, b=4))
assert raises(lambda: f())

def g(a, b=1, c=2, *rest, d=3, **kw):
    return a, b, c, rest, d, kw

assert g(0) == (0, 1, 2, (), 3, {})
assert g(0, 9) == (0, 9, 2, (), 3, {})
assert g(0, 9, 8, 7, 6) == (0, 9, 8, (7, 6), 3, {})
assert g(0, c=8, d=7, e=6) == (0, 1, 8, (), 7, {'e': 6})
assert g(0, 9, 8, 7, d=5) == (0, 9, 8, (7,), 5, {})
assert raises(lambda: g(0, 9, b=1))


# keyword-only parameters after a bare `*`
def k(a, *, b, c=7):
    return a, b, c

assert k(1, b=2) == (1, 2, 7)
assert k(a=1, b=2, c=3) == (1, 2, 3)
assert k(c=3, b=2, a=1) == (1, 2, 3)
assert k(*[1], **{'b': 2}) == (1, 2, 7)
assert raises(lambda: k(1))             # b is required
assert raises(lambda: k(1, 2))          # and takes no positional value
assert raises(lambda: k(1, 2, b=3))
assert raises(lambda: k(1, c=3))
assert raises(lambda: k(1, b=2, b2=3))

# ... and after *args
def k2(a, *args, b, c=7, **kw):
    return a, args, b, c, kw

assert k2(1, b=2) == (1, (), 2, 7, {})
assert k2(1, 2, 3, b=4, z=5) == (1, (2, 3), 4, 7, {'z': 5})
assert raises(lambda: k2(1, 2, 3))

def only(*, x, y=2):
    return x, y

assert only(x=1) == (1, 2)
assert only(y=3, x=1) == (1, 3)
assert raises(lambda: only(1))
assert raises(lambda: only())
assert raises(lambda: only(y=3))

# their defaults may be any expression, evaluated where the def runs
BASE = 10
def scaled(v, *, by=BASE * 2, tag=[BASE]):
    return v * by, tag

BASE = 0
assert scaled(1) == (20, [10])
assert scaled(1, by=3)[0] == 3
assert scaled(1)[1] is scaled(2)[1]

def mixed(v, *, need, by=len('abc'), also, last='z'):
    return v, need, by, also, last

assert mixed(1, need=2, also=3) == (1, 2, 3, 3, 'z')
assert mixed(1, also=3, last=None, need=2, by=0) == (1, 2, 0, 3, None)
assert raises(lambda: mixed(1, need=2))


# positional-only parameters
def p(a, b, /):
    return a, b

assert p(1, 2) == (1, 2)
assert raises(lambda: p(1, b=2))
assert raises(lambda: p(a=1, b=2))
assert raises(lambda: p(1))
assert p(1, 2) == (1, 2)

def p2(a, b=5, /, c=6, *, d=7):
    return a, b, c, d

assert p2(1) == (1, 5, 6, 7)
assert p2(1, 2, 3) == (1, 2, 3, 7)
assert p2(1, c=3, d=4) == (1, 5, 3, 4)
assert raises(lambda: p2(1, b=2))
assert raises(lambda: p2(1, 2, 3, 4))

# their names stay free for **kwargs
def p3(a, b=2, /, **kw):
    return a, b, kw

assert p3(1, a=2, b=3) == (1, 2, {'a': 2, 'b': 3})
assert p3(1, 9, b=3) == (1, 9, {'b': 3})
assert raises(lambda: p3(a=2))

def p4(a, /, b, *rest, c):
    return a, b, rest, c

assert p4(1, 2, 3, c=4) == (1, 2, (3,), 4)
assert p4(1, c=4, b=2) == (1, 2, (), 4)
assert raises(lambda: p4(b=2, c=4, a=1))


# methods, lambdas, generators
class C:
    def __init__(self, *, size, fill=0):
        self.size = size
        self.fill = fill

    def m(self, x, /, y=1, *rest, z, w=4):
        return x, y, rest, z, w

    @staticmethod
    def s(*, key):
        return key

    @classmethod
    def c(cls, a, b=2, *rest):
        return a, b, rest

obj = C(size=3)
assert (obj.size, obj.fill) == (3, 0)
assert C(fill=1, size=2).fill == 1
assert raises(lambda: C(3))
assert raises(lambda: C())
assert obj.m(1, z=2) == (1, 1, (), 2, 4)
assert obj.m(1, 2, 3, z=4, w=5) == (1, 2, (3,), 4, 5)
assert raises(lambda: obj.m(1))
assert raises(lambda: obj.m(x=1, z=2))
assert C.s(key=1) == 1 and obj.s(key=2) == 2
assert raises(lambda: C.s(1))
assert C.c(1, 2, 3) == (1, 2, (3,)) and obj.c(1) == (1, 2, ())

lam = lambda a, b=2, *r, c, d=4: (a, b, r, c, d)
assert lam(1, c=3) == (1, 2, (), 3, 4)
assert lam(1, 5, 6, c=3) == (1, 5, (6,), 3, 4)
assert raises(lambda: lam(1))
assert (lambda *, q: q)(q=5) == 5
assert (lambda a, /, b: (a, b))(1, b=2) == (1, 2)

def gen(a, b=2, *rest, c):
    yield a, b, rest, c

assert list(gen(1, c=3)) == [(1, 2, (), 3)]
assert list(gen(1, 5, 6, c=3)) == [(1, 5, (6,), 3)]
assert raises(lambda: gen(1))

def outer(n):
    def inner(a, b=n, *rest, c=n * 2):
        return a, b, rest, c
    return inner

assert outer(3)(1) == (1, 3, (), 6)
assert outer(3)(1, 2, 4, c=5) == (1, 2, (4,), 5)


# compiled callers take the same binding path
def hot():
    total = 0
    for i in range(3000):
        total += k(i, b=1)[0] + f(i, 2, 3)[1] + p(i, 1)[0] + only(x=i)[0]
    return total

assert hot() == 13501500


# rejected parameter lists
def bad(src):
    try:
        exec(src, {})
    except SyntaxError:
        return True
    return False

assert bad('def f(a=1, b): pass')
assert bad('def f(*, **kw): pass')
assert bad('def f(a, *): pass')
assert bad('def f(*): pass')
assert bad('def f(*a, *b): pass')
assert bad('def f(*a, *, b): pass')
assert bad('def f(/, a): pass')
assert bad('def f(a, /, b, /): pass')
assert bad('def f(*a, /): pass')
assert bad('def f(**kw, a): pass')
assert bad('def f(a, *r, a): pass')
assert bad('def f(a, /, *, a): pass')
assert bad('lambda *: 0')
assert not bad('def f(a, b=1, /, c=2, *r, d, e=3, **kw,): pass')


# inspect reports the kinds
from inspect import signature, Parameter

def full(a, b=1, /, c=2, *rest, d, e=3, **kw):
    pass

sig = signature(full)
assert str(sig) == '(a, b=1, /, c=2, *rest, d, e=3, **kw)'
assert [q.kind for q in sig.parameters.values()] == [
    Parameter.POSITIONAL_ONLY, Parameter.POSITIONAL_ONLY, Parameter.POSITIONAL_OR_KEYWORD,
    Parameter.VAR_POSITIONAL, Parameter.KEYWORD_ONLY, Parameter.KEYWORD_ONLY, Parameter.VAR_KEYWORD]
assert sig.parameters['d'].default is Parameter.empty
assert sig.parameters['e'].default == 3
assert sig.parameters['b'].default == 1
assert str(signature(k)) == '(a, *, b, c=7)'
assert str(signature(p)) == '(a, b, /)'
assert str(signature(f)) == '(a, b=1, *rest)'
assert str(signature(k2)) == '(a, *args, b, c=7, **kw)'
assert str(signature(only)) == '(*, x, y=2)'
assert str(signature(obj.m)) == '(x, /, y=1, *rest, z, w=4)'

print('ok')
