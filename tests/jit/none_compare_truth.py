"""`x == None`, `x != None` and the truth of an instance, in compiled code.

Compiled code answers them itself when the class of `x` leaves equality and
truth as object defines them (no __eq__/__ne__, no __bool__/__len__ anywhere
in its MRO), and asks the class otherwise. The answer must follow the class
as it is at each moment: methods added, replaced and removed while the loops
are hot.
"""


class Plain:
    def __init__(self, v):
        self.v = v


class Eq:
    def __init__(self, v):
        self.v = v

    def __eq__(self, other):
        return other is None and self.v < 0


class Ne:
    def __init__(self, v):
        self.v = v

    def __ne__(self, other):
        return self.v % 2 == 0


class Truthy:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        return self.v > 2


class Sized:
    def __init__(self, v):
        self.v = v

    def __len__(self):
        return self.v


def eq_none(xs, n):
    hits = 0
    for i in range(n):
        if xs[i & 7] == None:
            hits += 1
    return hits


def ne_none(xs, n):
    hits = 0
    for i in range(n):
        if xs[i & 7] != None:
            hits += 1
    return hits


def none_eq(xs, n):
    hits = 0
    for i in range(n):
        if None == xs[i & 7]:
            hits += 1
    return hits


def truth(xs, n):
    hits = 0
    for i in range(n):
        if xs[i & 7]:
            hits += 1
    return hits


def falsity(xs, n):
    hits = 0
    for i in range(n):
        if not xs[i & 7]:
            hits += 1
    return hits


def both(xs, n):
    hits = 0
    for i in range(n):
        x = xs[i & 7]
        if x != None and x:
            hits += 1
    return hits


def value_of(xs, n):
    out = []
    for i in range(n):
        x = xs[i & 7]
        out.append((x == None, x != None, bool(x), not x))
    return out


N = 4000
plain = [Plain(i) for i in range(8)]
with_none = [Plain(0), None, Plain(2), None, None, Plain(5), Plain(6), None]
for _ in range(4):
    assert eq_none(plain, N) == 0 and ne_none(plain, N) == N and none_eq(plain, N) == 0
    assert eq_none(with_none, N) == N // 2 and ne_none(with_none, N) == N // 2
    assert none_eq(with_none, N) == N // 2
    assert truth(plain, N) == N and falsity(plain, N) == 0
    assert truth(with_none, N) == N // 2 and falsity(with_none, N) == N // 2
    assert both(with_none, N) == N // 2

# every kind of value in the same loops
mixed = [0, 1, '', 'a', [], [0], None, Plain(1)]
for _ in range(4):
    assert eq_none(mixed, N) == N // 8 and ne_none(mixed, N) == N - N // 8
    assert truth(mixed, N) == N // 2 and falsity(mixed, N) == N // 2
    assert both(mixed, N) == N // 2
assert value_of(mixed, 8) == [
    (False, True, False, True), (False, True, True, False), (False, True, False, True),
    (False, True, True, False), (False, True, False, True), (False, True, True, False),
    (True, False, False, True), (False, True, True, False)]
more = [0.0, 2.5, (), (1,), {}, {1: 2}, False, True]
for _ in range(4):
    assert eq_none(more, N) == 0 and truth(more, N) == N // 2

# classes that define the answers
eqs = [Eq(i - 4) for i in range(8)]           # v < 0 for the first four
for _ in range(4):
    assert eq_none(eqs, N) == N // 2
    assert none_eq(eqs, N) == N // 2          # None == x asks x's reflected __eq__
    assert ne_none(eqs, N) == N // 2          # != is the inverse of __eq__
nes = [Ne(i) for i in range(8)]
for _ in range(4):
    assert ne_none(nes, N) == N // 2
    assert eq_none(nes, N) == 0               # == stays identity
ts = [Truthy(i) for i in range(8)]
for _ in range(4):
    assert truth(ts, N) == N * 5 // 8 and falsity(ts, N) == N * 3 // 8
    assert both(ts, N) == N * 5 // 8
ss = [Sized(i % 2) for i in range(8)]
for _ in range(4):
    assert truth(ss, N) == N // 2 and falsity(ss, N) == N // 2


# subclasses inherit the answers
class SubPlain(Plain):
    pass


class SubEq(Eq):
    pass


class SubTruthy(Truthy):
    pass


subs = [SubPlain(1), SubEq(-1), SubTruthy(0), SubTruthy(9), SubEq(1), SubPlain(0), None, None]
for _ in range(4):
    assert eq_none(subs, N) == N * 3 // 8
    assert truth(subs, N) == N * 5 // 8


# the class changes while the loops are hot
for _ in range(3):
    assert eq_none(plain, N) == 0 and truth(plain, N) == N

Plain.__eq__ = lambda self, other: other is None and self.v >= 4
for _ in range(3):
    assert eq_none(plain, N) == N // 2
    assert ne_none(plain, N) == N // 2
    assert truth(plain, N) == N
del Plain.__eq__
for _ in range(3):
    assert eq_none(plain, N) == 0 and ne_none(plain, N) == N

Plain.__bool__ = lambda self: self.v == 3
for _ in range(3):
    assert truth(plain, N) == N // 8 and falsity(plain, N) == N - N // 8
    assert both(plain, N) == N // 8
del Plain.__bool__
Plain.__len__ = lambda self: self.v & 1
for _ in range(3):
    assert truth(plain, N) == N // 2
    assert truth([SubPlain(i) for i in range(8)], N) == N // 2      # and its subclasses
del Plain.__len__
for _ in range(3):
    assert truth(plain, N) == N and falsity(plain, N) == 0
    assert truth([SubPlain(i) for i in range(8)], N) == N

Plain.__ne__ = lambda self, other: False
for _ in range(3):
    assert ne_none(plain, N) == 0 and eq_none(plain, N) == 0
del Plain.__ne__
for _ in range(3):
    assert ne_none(plain, N) == N


# __eq__ that raises, and one that answers NotImplemented
class Bad:
    def __eq__(self, other):
        raise KeyError('no')


class Shy:
    def __eq__(self, other):
        return NotImplemented


bad = [Plain(1)] * 7 + [Bad()]
for _ in range(3):
    try:
        eq_none(bad, N)
        assert False
    except KeyError:
        pass
shy = [Shy() for _ in range(8)]
for _ in range(3):
    assert eq_none(shy, N) == 0 and ne_none(shy, N) == N


# `is None` is untouched by any of it
def is_none(xs, n):
    hits = 0
    for i in range(n):
        if xs[i & 7] is None:
            hits += 1
    return hits


for _ in range(3):
    assert is_none(eqs, N) == 0 and is_none(with_none, N) == N // 2
