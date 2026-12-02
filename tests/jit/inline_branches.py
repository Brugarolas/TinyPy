# Exercise both sides after the caller has compiled using an integer profile.
def piecewise(x, y):
    z = x + 3
    if z < y:
        z = z * 2
    else:
        z = z - y
    if z >= 10:
        return z + y
    return z - 1


def call(x, y):
    return piecewise(x, y)


def choose(x, value):
    if x:
        return value
    return 17


def call_choose(x, value):
    return choose(x, value)


def predicates(x, y):
    if x == y:
        return 1
    if x != 3:
        if x <= y:
            return 2
        return 3
    if x > y:
        return 4
    return 5


def call_predicates(x, y):
    return predicates(x, y)


for i in range(400):
    x = i % 31 - 15
    y = i % 17 - 8
    z = x + 3
    z = z * 2 if z < y else z - y
    assert call(x, y) == (z + y if z >= 10 else z - 1)
    assert call_choose(x, 'untouched') == ('untouched' if x else 17)
    assert call_predicates(x, y) == predicates(x, y)

assert call(4.5, 12.5) == 27.5
assert call_choose([], 'untouched') == 17
assert call_choose([1], 'untouched') == 'untouched'
large = 9223372036854775807
assert call(large, 2) == piecewise(large, 2)

events = []


class Number:
    def __add__(self, value):
        events.append(value)
        return 8


class Compare:
    def __gt__(self, value):
        events.append(value)
        return False

    def __rsub__(self, value):
        return value - 2


assert call(Number(), 12) == 28
assert events == [3]
events.clear()
assert call(4, Compare()) == 4
assert events == [7]
original = piecewise
piecewise = lambda x, y: 123
assert call(1, 2) == 123
piecewise = original
assert call(1, 2) == 1


class Calculator:
    def select(self, x, y):
        if x < y:
            return x + 1
        return y - 1


def method(obj, x, y):
    return obj.select(x, y)


obj = Calculator()
for i in range(100):
    assert method(obj, i, 50) == (i + 1 if i < 50 else 49)
Calculator.select = lambda self, x, y: 99
assert method(obj, 1, 2) == 99


# Guards for sibling paths must not leave the second path unguarded. An unused
# argument of another type may trigger fallback, but must not run its operator.
def sibling(x, y, z):
    if x < 0:
        return y + 1
    return z * 2


def call_sibling(x, y, z):
    return sibling(x, y, z)


for i in range(100):
    assert call_sibling(i - 50, 7, 3) == (8 if i < 50 else 6)
assert call_sibling(1, [], 3) == 6
assert call_sibling(-1, 7, []) == 8
assert call_sibling(1, 7, [3]) == [3, 3]
assert call_sibling(-1, 2.5, 3) == 3.5


# Calls with effects and backedges must stay on the ordinary call path.
def effect(x):
    if x:
        events.append(x)
    return x + 1


def call_effect(x):
    return effect(x)


def loop(x):
    while x < 10:
        x += 1
    return x


def call_loop(x):
    return loop(x)


events.clear()
for i in range(100):
    assert call_effect(i) == i + 1
    assert call_loop(i) == (10 if i < 10 else i)
assert events == list(range(1, 100))
