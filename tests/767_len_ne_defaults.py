"""len() of what has no length, and the default `!=`.

len() raises TypeError for an object without __len__ (not AttributeError),
takes its result through __index__ and refuses a negative one. `!=` without a
__ne__ of its own is the negation of the class's __eq__ at the moment of the
comparison: also when __eq__ is assigned, replaced or deleted after the class
statement, and a __ne__ inherited from a base wins over the default.
"""


def raised(fn):
    try:
        fn()
    except Exception as e:
        return type(e).__name__, str(e)
    return None


# --- len ---
assert raised(lambda: len(5)) == ('TypeError', "object of type 'int' has no len()")
assert raised(lambda: len(2.5)) == ('TypeError', "object of type 'float' has no len()")
assert raised(lambda: len(None)) == ('TypeError', "object of type 'NoneType' has no len()")
assert raised(lambda: len(object())) == ('TypeError', "object of type 'object' has no len()")
assert raised(lambda: len(True)) == ('TypeError', "object of type 'bool' has no len()")
assert raised(lambda: len(len))[0] == 'TypeError'


class Negative:
    def __len__(self):
        return -1


class Text:
    def __len__(self):
        return 'x'


class Three:
    def __index__(self):
        return 3


class ByIndex:
    def __len__(self):
        return Three()


class ByBool:
    def __len__(self):
        return True


class NoLen:
    pass


assert raised(lambda: len(Negative())) == ('ValueError', '__len__() should return >= 0')
assert raised(lambda: len(Text())) == ('TypeError', "'str' object cannot be interpreted as an integer")
assert raised(lambda: len(NoLen())) == ('TypeError', "object of type 'NoLen' has no len()")
assert len(ByIndex()) == 3 and len(ByBool()) == 1


def lengths(xs):
    total = 0
    for x in xs:
        try:
            total += len(x)
        except TypeError:
            total += 100
    return total


for _ in range(300):
    assert lengths([[1], 'ab', 5, (1, 2, 3), None, {1: 2}, 2.5, NoLen(), ByIndex()]) == 410

# --- the default != ---
class P:
    def __init__(self, v):
        self.v = v


p = P(5)
assert (p != None, p == None, p != p) == (True, False, False)
P.__eq__ = lambda self, other: True
assert (p != None, p == None, p != 3, p != p) == (False, True, False, False)
P.__eq__ = lambda self, other: False
assert (p != None, p == None, p != p) == (True, False, True)
del P.__eq__
assert (p != None, p == None, p != p) == (True, False, False)


class Q:
    def __eq__(self, other):
        return True


q = Q()
assert '__ne__' not in vars(Q)
assert (q != 1, q == 1) == (False, True)
del Q.__eq__
assert (q != 1, q == 1) == (True, False)


class R(Q):
    pass


Q.__eq__ = lambda s, o: True
assert (R() != 1, R() == 1) == (False, True)


class OnlyNe:
    def __ne__(self, other):
        return 'OnlyNe.ne'


class EqUnder(OnlyNe):
    def __eq__(self, other):
        return True


assert (EqUnder() != 1) == 'OnlyNe.ne'
assert (EqUnder() == 1) is True


class Listy:
    def __init__(self, r):
        self.r = r

    def __eq__(self, other):
        return self.r


assert (Listy([1]) != 1) is False and Listy([1]) == 1
assert (Listy([]) != 1) is True


class Partial:
    def __eq__(self, other):
        if isinstance(other, Partial):
            return True
        return NotImplemented


assert (Partial() != Partial(), Partial() != 1, 1 != Partial(), Partial() == 1) == (False, True, True, False)
assert ([Partial()] != [Partial()], [Partial()] == [1]) == (False, False)
assert object.__ne__(Partial(), Partial()) is False
assert object.__ne__(Partial(), 3) is NotImplemented
assert object.__ne__(1, 1) is False and object.__ne__(1, 2) is True


class Raises:
    def __eq__(self, other):
        raise KeyError('eq')


assert raised(lambda: Raises() != 1) == ('KeyError', "'eq'")


def differ(xs, y, n):
    hits = 0
    for i in range(n):
        if xs[i & 3] != y:
            hits += 1
    return hits


items = [P(1), Q(), Partial(), Listy([])]
for _ in range(4):
    assert differ(items, 1, 2000) == 1500        # P, Partial, Listy([]) differ; Q equals all
P.__eq__ = lambda self, other: True
for _ in range(4):
    assert differ(items, 1, 2000) == 1000
del P.__eq__
for _ in range(4):
    assert differ(items, 1, 2000) == 1500
