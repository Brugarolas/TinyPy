# Multiple inheritance: C3 linearization, cooperative super(), isinstance,
# __mro__/__bases__/__subclasses__, mixins over a native base, error cases.

class A:
    def who(self): return "A"
    def hello(self): return "A.hello"
class B(A):
    def who(self): return "B"
    def only_b(self): return "only_b"
class C(A):
    def who(self): return "C"
    def hello(self): return "C.hello"
class D(B, C):
    pass

d = D()
assert d.who() == "B" and d.hello() == "C.hello" and d.only_b() == "only_b"
assert [k.__name__ for k in D.__mro__] == ['D', 'B', 'C', 'A', 'object']
assert [k.__name__ for k in D.__bases__] == ['B', 'C'] and D.__base__ is B
assert A.__bases__ == (object,) and object.__bases__ == ()
assert isinstance(d, A) and isinstance(d, B) and isinstance(d, C)
assert issubclass(D, C) and not issubclass(B, C) and issubclass(D, object)
assert type(d) is D and D.__mro__[0] is D

# cooperative __init__ along the MRO
class Base:
    def __init__(self, *args, **kwargs):
        self.trace = ["Base"]
class M1(Base):
    def __init__(self):
        super().__init__()
        self.trace.append("M1")
class M2(Base):
    def __init__(self):
        super().__init__()
        self.trace.append("M2")
class Both(M1, M2):
    def __init__(self):
        super().__init__()
        self.trace.append("Both")
assert Both().trace == ["Base", "M2", "M1", "Both"]
assert M1().trace == ["Base", "M1"]

# super() follows the instance's MRO, not the defining class's base
class X:
    def f(self): return ["X"]
class Y(X):
    def f(self): return super().f() + ["Y"]
class Z(X):
    def f(self): return super().f() + ["Z"]
class W(Y, Z):
    def f(self): return super().f() + ["W"]
assert W().f() == ["X", "Z", "Y", "W"] and Y().f() == ["X", "Y"]
assert super(Y, W()).f() == ["X", "Z"]
assert super(W, W()).f() == ["X", "Z", "Y"]

# classmethods: super() binds the receiving class
class Counter:
    count = 0
    @classmethod
    def make(cls): return cls.__name__
    @staticmethod
    def kind(): return "counter"
class Named:
    label = "named"
    @classmethod
    def make(cls): return "Named:" + cls.__name__
class CN(Counter, Named):
    @classmethod
    def make(cls): return "CN:" + super().make()
    @classmethod
    def kind(cls): return "CN/" + super().kind()
assert CN.make() == "CN:CN" and CN().make() == "CN:CN"
assert CN.kind() == "CN/counter" and CN.label == "named" and CN.count == 0
class NC(Named, Counter):
    @classmethod
    def make(cls): return "NC:" + super().make()
assert NC.make() == "NC:Named:NC"

# a native base first, pure Python mixins after it
class L(dict):
    def total(self): return sum(self.values())
class Mixin:
    def describe(self): return "len=%d" % len(self)
class ML(L, Mixin):
    pass
ml = ML([(1, 1), (2, 2), (3, 3)])
ml[4] = 4
assert ml.total() == 10 and ml.describe() == "len=4" and isinstance(ml, dict)
assert [k.__name__ for k in ML.__mro__] == ['ML', 'L', 'dict', 'Mixin', 'object']

# diamond with class attributes and overrides at every level
class Root:
    tag = "root"
    def path(self): return ["Root"]
class Left(Root):
    tag = "left"
    def path(self): return ["Left"] + super().path()
class Right(Root):
    def path(self): return ["Right"] + super().path()
class Bottom(Left, Right):
    def path(self): return ["Bottom"] + super().path()
assert Bottom.tag == "left" and Right.tag == "root"
assert Bottom().path() == ["Bottom", "Left", "Right", "Root"]
assert [k.__name__ for k in Bottom.__mro__] == ['Bottom', 'Left', 'Right', 'Root', 'object']

# deeper merges (the classic C3 example)
class O: pass
class F(O): pass
class E(O): pass
class DD(O): pass
class CC(DD, F): pass
class BB(DD, E): pass
class AA(BB, CC): pass
assert [k.__name__ for k in AA.__mro__] == ['AA', 'BB', 'CC', 'DD', 'E', 'F', 'O', 'object']

# subclass listing sees every direct base
assert D in B.__subclasses__() and D in C.__subclasses__()
assert sorted(s.__name__ for s in A.__subclasses__()) == ['B', 'C']

# instances and dunders through the MRO
class HasEq:
    def __init__(self, v): self.v = v
    def __eq__(self, other): return isinstance(other, HasEq) and self.v == other.v
    def __ne__(self, other): return not self == other
    def __hash__(self): return hash(self.v)
class Tagged:
    def tag(self): return "t"
class Both2(Tagged, HasEq):
    pass
assert Both2(1) == Both2(1) and Both2(1) != Both2(2) and Both2(3).tag() == "t"
assert len({Both2(1), Both2(1), Both2(2)}) == 2

# errors
try:
    class Bad(A, B): pass
    assert False
except TypeError:
    pass
try:
    class Dup(A, A): pass
    assert False
except TypeError:
    pass
# the native base gives the instance layout wherever it stands in the list
class Lay(Mixin, dict): pass
lay = Lay()
lay["k"] = 1
assert isinstance(lay, dict) and isinstance(lay, Mixin) and lay["k"] == 1 and len(lay) == 1
assert Lay.__mro__ == (Lay, Mixin, dict, object) and Lay.__base__ is dict
assert Lay.__bases__ == (Mixin, dict)
# two different native layouts cannot be combined
try:
    class Lay2(dict, Exception): pass
    assert False
except TypeError:
    pass

# single inheritance keeps its exact shape
class S1: pass
class S2(S1): pass
assert S2.__mro__ == (S2, S1, object) and S2.__bases__ == (S1,) and S2.__base__ is S1
