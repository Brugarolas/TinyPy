events = []


class Number:
    def __add__(self, other):
        events.append(other)
        return 10


def expression(x, y):
    a = x + y
    b = x - y
    c = a * b
    d = a + b
    e = c - d
    return e * 2


def caller(x, y):
    return expression(x, y)


def late_guard(x, y):
    a = x * 2
    b = y + 3
    return a + b


def call_late(x, y):
    return late_guard(x, y)


def unused(x, y):
    z = x + y
    return y


def call_unused(x, y):
    return unused(x, y)


for i in range(100):
    assert caller(i, 2) == ((i + 2) * (i - 2) - (i + 2 + i - 2)) * 2
    assert call_late(i, 3) == i * 2 + 6
    assert call_unused(i, 3) == 3
assert caller(5.5, 2.5) == 26.0
assert call_late(5, Number()) == 20
assert events == [3]
events.clear()
assert call_unused(Number(), 3) == 3
assert events == [3]

# Each intermediate can overflow even if the final mathematical result fits.
large = 9223372036854775807
assert caller(large, 2) == expression(large, 2)
assert call_late(large, 1) == late_guard(large, 1)
try:
    call_late(5, [])
    assert False
except TypeError:
    pass
assert call_late(5, 3) == 16

original = expression
expression = lambda x, y: 123
assert caller(4, 2) == 123
expression = original
assert caller(4, 2) == 8
