"""Classes inside functions and classes; __eq__ without __ne__."""

EXPECTED = {
    'local_class': "(3, 'Inner')",
    'captures': '(10, 5, 20)',
    'late_binding': '2',
    'inherit_super': "('hello child!', True, True)",
    'body_names': '(2, [1, 2], [1, 2])',
    'body_shadow': "EXC NameError name 'x' is not defined",
    'class_in_class': "(7, 'inner', 'o', 'Inner')",
    'module_nested': '(1, 2, 2)',
    'decorated': "(True, 'T')",
    'in_loop': '([0, 1, 2], True)',
    'descriptors': "(5, 'static', 'P')",
    'local_exception': "('code 7', 7)",
    'factory': '(1, 2, 101, True)',
    'eq_only': '(True, False, True, False)',
    'eq_only_module': '(True, False, True, True, False, True)',
    'local_iter': '([1, 2, 3], [2, 4, 6])',
    'body_statements': "(6, [0, 1, 4], 'A', True)",
    'in_generator': '[1, 2]',
    'lambda_attr': "('lam', 0)",
    'class_in_method': 'hi',
    'dunder': "('A([1, 2])', 2, False, 'A([1, 2])')",
    'mro': "(['C', 'B', 'A', 'object'], True)",
    'return_in_class': 'SyntaxError',
    'inplace_in_class': '10',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

def c1():
    class Inner:
        v = 3
        def get(self): return self.v
    return Inner().get(), Inner.__name__
case('local_class', c1)

def c2(k):
    class Scaled:
        factor = k
        def __init__(self, x): self.x = x
        def value(self): return self.x * k
        def twice(self): return Scaled(self.x * 2)
    return Scaled(2).value(), Scaled.factor, Scaled(2).twice().value()
case('captures', lambda: c2(5))

def c3():
    x = 1
    class C:
        def m(self): return x
    x = 2
    return C().m()
case('late_binding', c3)

def c4():
    class Base:
        def who(self): return 'base'
        def hello(self): return 'hello ' + self.who()
    class Child(Base):
        def who(self): return 'child'
        def hello(self): return super().hello() + '!'
    return Child().hello(), isinstance(Child(), Base), Child.__mro__[1] is Base
case('inherit_super', c4)

def c5():
    class A:
        x = 1
        y = x + 1
        z = [x, y]
        def f(self): return self.z
        g = f
    return A.y, A().g(), A.z
case('body_names', c5)

def c6(x):
    class A:
        y = x          # the function's x
        x = 10         # now the class has one
        w = x + 1      # ... and reads its own
    return A.y, A.x, A.w, x
case('body_shadow', lambda: c6(1))

def c7():
    class Outer:
        class Inner:
            v = 7
            def m(self): return 'inner'
        def make(self): return Outer.Inner()
        tag = 'o'
    return Outer.Inner.v, Outer().make().m(), Outer.tag, Outer.Inner.__name__
case('class_in_class', c7)

class Mod:
    class Nested:
        k = 1
        class Deep:
            k = 2
    after = Nested.k + 1
case('module_nested', lambda: (Mod.Nested.k, Mod.Nested.Deep.k, Mod.after))

def c8():
    def deco(cls):
        cls.tagged = True
        return cls
    @deco
    class T:
        pass
    return T.tagged, T.__name__
case('decorated', c8)

def c9():
    out = []
    for i in range(3):
        class K:
            idx = i
            def get(self): return self.idx
        out.append(K)
    return [k().get() for k in out], out[0] is not out[1]
case('in_loop', c9)

def c10():
    class P:
        def __init__(self, v): self._v = v
        @property
        def v(self): return self._v
        @v.setter
        def v(self, nv): self._v = nv
        @staticmethod
        def s(): return 'static'
        @classmethod
        def c(cls): return cls.__name__
    p = P(1); p.v = 5
    return p.v, P.s(), P.c()
case('descriptors', c10)

def c11():
    class E(Exception):
        def __init__(self, code): super().__init__('code %d' % code); self.code = code
    try:
        raise E(7)
    except E as e:
        return str(e), e.code
case('local_exception', c11)

def c12():
    def make(n):
        class Counter:
            count = n
            def bump(self):
                Counter.count += 1
                return Counter.count
        return Counter
    a, b = make(0), make(100)
    return a().bump(), a().bump(), b().bump(), a is not b
case('factory', c12)

def c13():
    class A:
        def __eq__(self, o): return isinstance(o, A)
    return A() == A(), A() != A(), A() != 1, A() == 1
case('eq_only', c13)

class EqOnly:
    def __init__(self, v): self.v = v
    def __eq__(self, o): return self.v == o.v
class EqSub(EqOnly):
    def __eq__(self, o): return False
case('eq_only_module', lambda: (EqOnly(1) == EqOnly(1), EqOnly(1) != EqOnly(1), EqOnly(1) != EqOnly(2), EqSub(1) != EqSub(1), [EqOnly(1)] != [EqOnly(1)], EqOnly(1) in [EqOnly(1)]))

def c14():
    class It:
        def __init__(self): self.n = 0
        def __iter__(self): return self
        def __next__(self):
            self.n += 1
            if self.n > 3: raise StopIteration
            return self.n
    return list(It()), [v * 2 for v in It()]
case('local_iter', c14)

def c15():
    class A:
        total = 0
        for i in range(4):
            total += i
        sq = [v * v for v in range(3)]
        name = 'A' if total > 3 else 'a'
    return A.total, A.sq, A.name, hasattr(A, 'i')
case('body_statements', c15)

def c16():
    def gen():
        class G:
            v = 1
        yield G.v
        yield G().v + 1
    return list(gen())
case('in_generator', c16)

def c17():
    f = lambda: 0
    class L:
        m = lambda self: 'lam'
        def use(self): return f()
    return L().m(), L().use()
case('lambda_attr', c17)

class WithImport:
    def meth(self):
        class Local:
            def hi(self): return 'hi'
        return Local().hi()
case('class_in_method', lambda: WithImport().meth())

def c18():
    class A:
        def __init__(self): self.items = []
        def add(self, v):
            self.items.append(v)
            return self
        def __repr__(self): return 'A(%r)' % self.items
        def __len__(self): return len(self.items)
    a = A().add(1).add(2)
    return repr(a), len(a), bool(A()), str(a)
case('dunder', c18)

def c19():
    class A: pass
    class B(A): pass
    class C(B, A): pass
    return [k.__name__ for k in C.__mro__], issubclass(C, A)
case('mro', c19)

def c20():
    try:
        exec('class Q:\n    return 1\n')
    except SyntaxError:
        return 'SyntaxError'
case('return_in_class', c20)

class Counted:
    n = 0
    n += 5
    n *= 2
case('inplace_in_class', lambda: Counted.n)
