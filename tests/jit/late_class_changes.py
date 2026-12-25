"""Classes made or changed while compiled code is hot.

A class statement does not move the type version (nothing can hold the class
before its body ends), so code compiled earlier keeps its guards; a change to
a finished class does move it, and the stale code is compiled again. Either
way the results must be those of the classes as they are now.
"""
import builtins


class P:
    def __init__(self, x):
        self.x = x

    def size(self):
        return len(self.x)

    def twice(self):
        return self.size() * 2


def hot(p, n):
    acc = 0
    for i in range(n):
        acc += p.size() + p.twice() + abs(i - 3) + min(i, 5)
    return acc


def base(n):
    return sum(abs(i - 3) + min(i, 5) for i in range(n))


N = 4000
p = P([1, 2])
B = base(N)
for _ in range(5):
    assert hot(p, N) == B + N * 6

# a class defined late: instances behave as their body says at once
def make_late(k):
    class Late:
        tag = k

        def __init__(self, v):
            self.v = v

        def get(self):
            return self.v + self.tag

        def __eq__(self, other):
            return self.v == other.v

    return Late


for k in range(40):
    L = make_late(k)
    assert L(1).get() == 1 + k and L(2) == L(2) and L(2) != L(3) and not (L(2) != L(2))
    assert hot(p, 200) == base(200) + 200 * 6
assert hot(p, N) == B + N * 6

# a decorator holds the class: what it resolved before a change must not survive it
def swap_init(cls):
    first = cls()
    assert first.v == 'old'

    def new_init(self):
        self.v = 'new'

    cls.__init__ = new_init
    assert cls().v == 'new'
    cls.extra = lambda self: self.v + '!'
    return cls


for _ in range(3):
    @swap_init
    class Decorated:
        def __init__(self):
            self.v = 'old'

    assert Decorated().v == 'new' and Decorated().extra() == 'new!'

# the class is not a subclass of its base while its body runs
seen = []


class Root:
    pass


class Child(Root):
    seen.append([c.__name__ for c in Root.__subclasses__()])
    x = 1

assert seen == [[]] and [c.__name__ for c in Root.__subclasses__()] == ['Child']

# type() with a namespace
T = type('T', (P,), {'size': lambda self: 100, 'k': 7})
assert T([1]).size() == 100 and T([1]).twice() == 200 and T.k == 7
assert hot(p, N) == B + N * 6

# methods replaced on a finished class, more times than stale code is recompiled
for round_ in range(8):
    extra = round_ + 1
    P.size = (lambda e: lambda self: len(self.x) + e)(extra)
    for _ in range(40):
        assert hot(p, 300) == base(300) + 300 * 3 * (2 + extra)
    del P.size
    P.size = lambda self: len(self.x)
    for _ in range(40):
        assert hot(p, 300) == base(300) + 300 * 6

# an attribute on an unrelated class, a dataclass and a namedtuple made late
class Other:
    pass


from dataclasses import dataclass
from collections import namedtuple

for i in range(6):
    Other.field = i

    @dataclass
    class D:
        a: int
        b: int = 2

    NT = namedtuple('NT', 'a b')
    assert D(i).a + D(i).b == i + 2 and NT(i, 1).a == i
    for _ in range(40):
        assert hot(p, 300) == base(300) + 300 * 6

# builtins: a new name, then one of the names the loop uses
builtins.late_builtin_name = 1
for _ in range(40):
    assert hot(p, 300) == base(300) + 300 * 6
saved_abs = builtins.abs
builtins.abs = lambda v: 0
try:
    for _ in range(40):
        assert hot(p, 300) == sum(min(i, 5) for i in range(300)) + 300 * 6
finally:
    builtins.abs = saved_abs
for _ in range(40):
    assert hot(p, 300) == base(300) + 300 * 6
del builtins.late_builtin_name
print('late_class_changes ok')
