# Exercise live temporaries, branch joins, contiguous operand windows and calls.

def hir_ra_merge(flag, x):
    return ((1000 if flag else 2000), x + 1000)


def hir_ra_windows(a, b, c, d):
    return ((a + b) * (c + d), [a * c, b * d, a + d])


def hir_ra_unpack(flag, a, b, c, d):
    x, y = (a, b) if flag else [c, d]
    return (x + y, x * y)


def hir_ra_callee(a, b, c=0):
    return a * 100 + b * 10 + c


def hir_ra_calls(a, b, c):
    return (hir_ra_callee(a, b, c), hir_ra_callee(b, a, c=c),
            hir_ra_callee(*[c, b], **{'c': a}))


def hir_ra_nested_calls(a, b):
    return hir_ra_callee(hir_ra_callee(a, b), hir_ra_callee(b, a), c=3)


def hir_ra_lend(n):
    result = 0
    for i in range(n):
        result += hir_ra_callee(i, 2, 1)
    return result


def hir_ra_loop(n):
    a, b = 1, 2
    for i in range(n):
        a, b = (a + i, b + 1) if i % 2 else [a + 1, b + i]
    return a, b


def hir_ra_reference(n):
    a, b = 1, 2
    for i in range(n):
        if i % 2:
            a = a + i
            b = b + 1
        else:
            a = a + 1
            b = b + i
    return a, b


def hir_ra_closure(x):
    y = x + 1
    def inner(z):
        return x + y + z
    return inner


class Value:
    def __init__(self, value, events):
        self.value = value
        self.events = events

    def __add__(self, other):
        self.events.append((self.value, other.value))
        return Value(self.value + other.value, self.events)


def hir_ra_effects(a, b, c):
    return (a + b, a + c, (a + b) + c)


for flag in (True, False):
    assert hir_ra_merge(flag, 7) == (1000 if flag else 2000, 1007)
    assert hir_ra_unpack(flag, 2, 3, 5, 7) == ((5, 6) if flag else (12, 35))
assert hir_ra_windows(2, 3, 5, 7) == (60, [10, 21, 9])
assert hir_ra_calls(1, 2, 3) == (123, 213, 321)
assert hir_ra_nested_calls(1, 2) == 14103
assert hir_ra_lend(100) == 497100
for n in (0, 1, 2, 13, 100):
    assert hir_ra_loop(n) == hir_ra_reference(n)
assert hir_ra_closure(11)(4) == 27
for i in range(50):
    events = []
    a, b, c = Value(1, events), Value(2, events), Value(4, events)
    x, y, z = hir_ra_effects(a, b, c)
    assert (x.value, y.value, z.value) == (3, 5, 7)
    assert events == [(1, 2), (1, 4), (1, 2), (3, 4)]
print('HIR register allocation semantic tests: ok')
