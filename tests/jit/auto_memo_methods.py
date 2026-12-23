# Automatic memoization of pure methods (interpreter/memo.h): a method that
# only calls methods on `self` is keyed on its other arguments, per receiver
# class; results must be indistinguishable from running every call.


class Solver:
    # Recursion through self goes through the table: without it this would
    # never finish.
    def fib(self, n):
        if n < 2:
            return n
        return self.fib(n - 1) + self.fib(n - 2)

    # The same through the class (a staticmethod calling itself).
    @staticmethod
    def sfib(n):
        if n < 2:
            return n
        return Solver.sfib(n - 1) + Solver.sfib(n - 2)

    # A staticmethod reached through self.
    def via_static(self, n):
        if n < 2:
            return n
        return Solver.sfib(n) + self.sfib(n - 1)

    # `self` never read: not part of the key.
    def squares(self, r):
        t = 0
        for i in range(r):
            t += i * i
        return t


s = Solver()
assert s.fib(90) == 2880067194370816120
assert Solver.sfib(90) == 2880067194370816120
assert s.sfib(80) == 23416728348467685
assert s.via_static(85) == 259695496911122585 + 160500643816367088
assert [s.fib(i) for i in range(10)] == [0, 1, 1, 2, 3, 5, 8, 13, 21, 34]
assert Solver().fib(91) == 4660046610375530309  # another receiver, same class
bound = s.fib
assert bound(92) == 7540113804746346429
assert s.squares(300) == 8955050 and Solver().squares(300) == 8955050

# Calls from a hot (compiled) loop.
total = 0
for i in range(20000):
    total += s.fib(20 + i % 5) + s.squares(i % 7)
assert total == 4000 * (6765 + 10946 + 17711 + 28657 + 46368) + sum(
    (i % 7) * ((i % 7) - 1) * (2 * (i % 7) - 1) // 6 for i in range(20000)), total


# A subclass overriding a method the memoized one calls: its receivers run
# the call (the table belongs to the first receiver's class).
class A:
    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n * 2


class B(A):
    def g(self, n):
        return n * 3


a, b = A(), B()
for k in range(50):
    assert a.f(k % 9) == 2 * sum(range(k % 9)), k
    assert b.f(k % 9) == 3 * sum(range(k % 9)), k


# The first receiver of the subclass: then the base's receivers run the call.
class C:
    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n + 1


class D(C):
    def g(self, n):
        return n + 2


c, d = C(), D()
for k in range(50):
    assert d.f(k % 9) == sum(range(k % 9)) + 2 * (k % 9), k
    assert c.f(k % 9) == sum(range(k % 9)) + (k % 9), k


# An instance attribute shadowing a method the memoized one calls.
class E:
    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n


e1, e2 = E(), E()
for k in range(20):
    assert e1.f(5) == 10 and e2.f(5) == 10
e1.g = lambda n: 100
assert e1.f(5) == 500
assert e2.f(5) == 10
del e1.g
assert e1.f(5) == 10


# Rebinding the method in the class: the next calls see it.
class F:
    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n


f = F()
for k in range(20):
    assert f.f(6) == 15
F.g = lambda self, n: n * 10
assert f.f(6) == 150
seen = []


def impure_g(self, n):
    seen.append(n)
    return n


F.g = impure_g
assert f.f(3) == 3 and f.f(3) == 3
assert seen == [0, 1, 2, 0, 1, 2], seen


# Methods reading or writing the receiver are not pure: always run.
class G:
    def __init__(self, k):
        self.k = k
        self.calls = 0

    def scaled(self, n):
        t = 0
        for i in range(n):
            t += self.k
        return t

    def counted(self, n):
        self.calls += 1
        t = 0
        for i in range(n):
            t += i
        return t


g = G(3)
assert g.scaled(4) == 12
g.k = 5
assert g.scaled(4) == 20
for k in range(10):
    g.counted(5)
assert g.calls == 10


# Rebinding the class a staticmethod recursion goes through.
class H:
    @staticmethod
    def h(n):
        if n <= 0:
            return 0
        return H.h(n - 1) + 2


assert H.h(30) == 60
saved = H


class H:
    @staticmethod
    def h(n):
        return 7


assert saved.h(30) == 9  # H.h(29) + 2, with the new H
H = saved
assert H.h(30) == 60


# A classmethod, exceptions, defaults and keyword arguments.
class K:
    @classmethod
    def c(cls, n):
        t = 0
        for i in range(n):
            t += i
        return t

    def checked(self, n):
        if n < 0:
            raise ValueError(n)
        t = 0
        for i in range(n):
            t += i
        return t

    def with_default(self, n, k=3):
        t = 0
        for i in range(n):
            t += k
        return t


kk = K()
assert K.c(10) == 45 and kk.c(10) == 45
for k in range(3):
    try:
        kk.checked(-1)
        assert False
    except ValueError:
        pass
assert kk.checked(10) == 45
assert kk.with_default(4) == 12 and kk.with_default(4, 5) == 20 and kk.with_default(4, k=2) == 8


# Mutual recursion through self.
class Parity:
    def is_even(self, n):
        if n == 0:
            return True
        return self.is_odd(n - 1)

    def is_odd(self, n):
        if n == 0:
            return False
        return self.is_even(n - 1)


p = Parity()
assert p.is_even(200) and not p.is_odd(200) and p.is_odd(201)


# A class deriving from a native type: left alone.
class Box(Exception):
    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n + 5


bx = Box()
for k in range(10):
    assert bx.f(4) == 26


# A classmethod calling through cls: the receiver is a class, run normally.
class M:
    @classmethod
    def c(cls, n):
        t = 0
        for i in range(n):
            t += cls.h(i)
        return t

    @staticmethod
    def h(n):
        return n * 2


class N(M):
    @staticmethod
    def h(n):
        return n * 3


for k in range(10):
    assert M.c(4) == 12 and N.c(4) == 18


# A class overriding __getattribute__: its methods are left alone.
class L:
    def __getattribute__(self, name):
        return object.__getattribute__(self, name)

    def f(self, n):
        t = 0
        for i in range(n):
            t += self.g(i)
        return t

    def g(self, n):
        return n


assert L().f(5) == 10

print("ok")
