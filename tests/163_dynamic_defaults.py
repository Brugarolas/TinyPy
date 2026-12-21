# Keyword defaults may be any expression, evaluated once where the def runs.
SYSTEM = [1, 2, 3]
K = 10

def f(x, bodies=SYSTEM, n=K * 2, label='fixed'):
    return x, bodies, n, label

assert f(0) == (0, [1, 2, 3], 20, 'fixed')
assert f(0)[1] is SYSTEM
assert f(1, [9], 5, 'z') == (1, [9], 5, 'z')
assert f(2, n=7) == (2, [1, 2, 3], 7, 'fixed')

# evaluated at definition time, not at call time
counter = 0
def bump():
    global counter
    counter += 1
    return counter
def g(v=bump()):
    return v
assert counter == 1 and g() == 1 and g() == 1 and counter == 1 and g(5) == 5

# a mutable default is shared between calls, as in Python
def acc(x, items=[]):
    items.append(x)
    return items
assert acc(1) == [1] and acc(2) == [1, 2] and acc(3, []) == [3] and acc(4) == [1, 2, 4]

# each execution of a nested def gets its own default
def make(k):
    def inner(x, scale=k * 2):
        return x * scale
    return inner
double, triple = make(1), make(3)
assert double(5) == 10 and triple(5) == 30 and double(5, 1) == 5

# lambdas
h = lambda a, b=K + 1, c=len(SYSTEM): a + b + c
assert h(0) == 14 and h(0, 1) == 4 and h(0, c=0) == 11
adders = [lambda x, i=i: x + i for i in range(3)]
assert [a(10) for a in adders] == [10, 11, 12]

# class attributes and methods
class Cfg:
    LIMIT = 4
    def take(self, n=LIMIT, extra=K):
        return n + extra
assert Cfg().take() == 14 and Cfg().take(1) == 11

# mixed literal and dynamic defaults keep their positions
def mixed(a, b=1, c=K, d=None, e=(1, 2), f=-3):
    return a, b, c, d, e, f
assert mixed(0) == (0, 1, 10, None, (1, 2), -3)
assert mixed(0, 1, 2, 3, 4, 5) == (0, 1, 2, 3, 4, 5)
assert mixed(0, f=9, c=8) == (0, 1, 8, None, (1, 2), 9)

# *args / **kwargs still work next to dynamic defaults
def var(a, *rest, b=K, **kw):
    return a, b, rest, kw
assert var(1) == (1, 10, (), {})
assert var(1, 3, 4, b=2, z=5) == (1, 2, (3, 4), {'z': 5})

# decorators receive the finished function (defaults already attached)
def deco(fn):
    return lambda *args: ('d', fn(*args))
@deco
def decorated(x=K):
    return x
assert decorated() == ('d', 10) and decorated(1) == ('d', 1)

# errors in a default expression surface at definition time
try:
    def bad(x=undefined_name):
        pass
    assert False
except NameError:
    pass

import inspect
sig = inspect.signature(f)
assert str(sig.parameters['n'].default) == '20'
print('ok')
