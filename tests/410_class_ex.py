class A:
    def __init__(self, a, __b):
        self.a = a
        self.__b = __b

    @property
    def b(self):
        return self.__b

    def add(self):
        return self.a + self.b

    def sub(self):
        return self.a - self.b
    
a = A(1, 2)
assert a.add() == 3
assert a.sub() == -1

assert A.__base__ is object

class B(A):
    def __init__(self, a, b, c):
        super().__init__(a, b)
        self.c = c

    def add(self):
        return self.a + self.b + self.c

    def sub(self):
        return self.a - self.b - self.c

assert B.__base__ is A    

b = B(1, 2, 3)
assert b.add() == 6
assert b.sub() == -4

class C(B):
    def __init__(self, a, b, c, d):
        super().__init__(a, b, c)
        self.d = d

    def add(self):
        return self.a + self.b + self.c + self.d

    def sub(self):
        return self.a - self.b - self.c - self.d
    
assert C.__base__ is B

c = C(1, 2, 3, 4)
assert c.add() == 10
assert c.sub() == -8

class D(C):
    def __init__(self, a, b, c, d, e):
        super().__init__(a, b, c, d)
        self.e = e

    def add(self):
        return super().add() + self.e

    def sub(self):
        return super().sub() - self.e
    
assert D.__base__ is C

d = D(1, 2, 3, 4, 5)
assert d.add() == 15
assert d.sub() == -13

assert isinstance(1, int)
assert isinstance(1, object)
assert isinstance(C, type)
assert isinstance(C, object)
assert isinstance(d, object)
assert isinstance(d, C)
assert isinstance(d, B)
assert isinstance(d, A)
assert isinstance(object, object)
assert isinstance(type, object)

assert isinstance(1, (float, int))
assert isinstance(1, (float, object))
assert not isinstance(1, (float, str))
assert isinstance(object, (int, type, float))
assert not isinstance(object, (int, float, str))

try:
    isinstance(1, (1, 2))
    exit(1)
except TypeError:
    pass

try:
    isinstance(1, 1)
    exit(1)
except TypeError:
    pass

class A:
    a = 1
    b = 2

assert A.a == 1
assert A.b == 2

class B(A):
    b = 3
    c = 4

# assert B.a == 1  ...bug here
assert B.b == 3
assert B.c == 4

if 1:
    class TrueClass:
        pass
else:
    class FalseClass:
        pass

assert TrueClass

# staticmethod and classmethod
class A():
    dd = 2

    def __init__(self):
        self.a = 1
        
    @staticmethod
    def static_method(txt):
        return txt
    
    @classmethod
    def class_method(cls, txt):
        return cls.__name__ + txt

assert A.static_method(123) == 123
assert A.class_method('123') == 'A123'
assert A().static_method(123) == 123
assert A().class_method('123') == 'A123'
assert A.dd == 2
assert A().dd == 2

class B(A): pass

assert B.dd == 2
assert B().dd == 2

assert B.static_method(123) == 123
assert B.class_method('123') == 'B123'
assert B().static_method(123) == 123
assert B().class_method('123') == 'B123'

# test super() with classmethod
class BaseClass:
    @classmethod
    def f(cls):
        return 'BaseClass'

class DerivedClass(BaseClass):
    @classmethod
    def f(cls):
        return super().f()

    
assert DerivedClass.f() == 'BaseClass'

# bad __init__
class A:
    def __new__(cls, *args, **kwargs):
        return 1

    def __init__(self):
        assert False

A()


# __new__ written as a static method (in the class body, or given to the class afterwards), and super() bound to a
# class: super(C, cls) in a __new__ or a classmethod
class StaticNew:
    @staticmethod
    def __new__(cls, *args):
        o = object.__new__(cls)
        o.made_by = 'static'
        return o

    def __init__(self, v):
        self.v = v


class StaticNewChild(StaticNew):
    def __new__(cls, v):
        o = super().__new__(cls, v)
        o.made_by += '+child'
        return o


assert StaticNew(1).made_by == 'static' and StaticNew(1).v == 1
assert StaticNewChild(2).made_by == 'static+child' and StaticNewChild(2).v == 2
assert StaticNew.__new__(StaticNew).made_by == 'static'


class LaterNew:
    def __init__(self, v):
        self.v = v


def later_new(cls, *args):
    o = object.__new__(cls)
    o.tag = len(args)
    return o


assert LaterNew(3).v == 3 and not hasattr(LaterNew(3), 'tag')
LaterNew.__new__ = staticmethod(later_new)
assert LaterNew(4).tag == 1 and LaterNew(4).v == 4


class ExplicitSuper:
    def __new__(cls, x):
        return super(ExplicitSuper, cls).__new__(cls)

    def __init__(self, x):
        self.x = x

    @classmethod
    def describe(cls):
        return cls.__name__


class ExplicitSuperChild(ExplicitSuper):
    def __new__(cls, x):
        o = super(ExplicitSuperChild, cls).__new__(cls, x)
        o.tag = 'child'
        return o

    @classmethod
    def describe(cls):
        return 'child of ' + super(ExplicitSuperChild, cls).describe()


class ExplicitSuperGrandchild(ExplicitSuperChild):
    pass


assert ExplicitSuper(5).x == 5
c = ExplicitSuperChild(6)
assert c.x == 6 and c.tag == 'child' and type(c) is ExplicitSuperChild
assert ExplicitSuperChild.describe() == 'child of ExplicitSuperChild'
assert ExplicitSuperGrandchild.describe() == 'child of ExplicitSuperGrandchild'
try:
    super(ExplicitSuperChild, ExplicitSuper)
    assert False
except TypeError as e:
    assert str(e) == 'super(type, obj): obj (type ExplicitSuper) is not an instance or subtype of type (ExplicitSuperChild).', str(e)
try:
    super(int, 'x')
    assert False
except TypeError as e:
    assert str(e) == 'super(type, obj): obj (instance of str) is not an instance or subtype of type (int).', str(e)


# a bound method answers with its function's name and documentation; staticmethod and classmethod have __func__
class Named:
    def meth(self):
        "the doc"
        return 1

    @staticmethod
    def st():
        return 2

    @classmethod
    def cm(cls):
        return cls

named = Named()
assert named.meth.__name__ == 'meth' and named.meth.__doc__ == 'the doc'
assert Named.cm.__name__ == 'cm' and named.meth.__func__ is Named.__dict__['meth']
assert Named.__dict__['st'].__func__() == 2 and Named.__dict__['st'].__func__.__name__ == 'st'
assert Named.__dict__['cm'].__func__(Named) is Named
