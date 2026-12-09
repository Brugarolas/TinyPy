# Automatic memoization of pure functions (interpreter/memo.h): results must
# be indistinguishable from running every call.
import gc

# Recursion goes through the table: without it this would never finish.
def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)

assert fib(90) == 2880067194370816120
assert [fib(i) for i in range(10)] == [0, 1, 1, 2, 3, 5, 8, 13, 21, 34]

# Calls from a hot (compiled) loop.
total = 0
for i in range(20000):
    total += fib(20 + i % 5)
assert total == 4000 * (6765 + 10946 + 17711 + 28657 + 46368), total

# Mutual recursion.
def is_even(n):
    if n == 0:
        return True
    return is_odd(n - 1)

def is_odd(n):
    if n == 0:
        return False
    return is_even(n - 1)

assert is_even(200) and not is_odd(200) and is_odd(201)

# Rebinding a global scalar the function reads.
K = 10
def add_k(x):
    s = 0
    for i in range(x):
        s += K
    return s

assert add_k(5) == 50
K = 20
assert add_k(5) == 100

# Rebinding a pure function it calls (the result must follow).
def base(x):
    return x + 1

def use_base(x):
    r = 0
    for i in range(2):
        r += base(x)
    return r

assert use_base(3) == 8
def base(x):
    return x * 10
assert use_base(3) == 60

# Shadowing a builtin in the module, then removing the shadow.
def with_abs(x):
    for i in range(1):
        pass
    return abs(x)

assert with_abs(-4) == 4
abs = lambda x: 99
assert with_abs(-4) == 99
del abs
assert with_abs(-4) == 4

# Replacing a builtin in the builtins module.
import builtins
original_abs = builtins.abs
builtins.abs = lambda x: -1
assert with_abs(-4) == -1
builtins.abs = original_abs
assert with_abs(-4) == 4

# Arguments that cannot be cached still run correctly.
def first_plus(x):
    for i in range(1):
        pass
    return x[0] + 1

assert first_plus([1]) == 2
assert first_plus([5]) == 6
assert first_plus((7,)) == 8

# Exceptions are never cached.
def inverse(x):
    for i in range(1):
        pass
    return 10 // x

for _ in range(3):
    try:
        inverse(0)
        assert False
    except ZeroDivisionError:
        pass
assert inverse(5) == 2

# Keys distinguish int, bool and float, and -0.0 from 0.0.
def tag(x):
    for i in range(1):
        pass
    return isinstance(x, bool) * 100 + isinstance(x, float) * 10 + isinstance(x, int)

true_tag = 100 + isinstance(True, int)  # bool is not an int subclass in TinyPy
assert tag(1) == 1 and tag(True) == true_tag and tag(1.0) == 10 and tag(1) == 1

def is_negative_zero(x):
    for i in range(1):
        pass
    return str(x) == '-0.0'

assert not is_negative_zero(0.0) and is_negative_zero(-0.0) and not is_negative_zero(0.0)

# Defaults and keyword calls bind the same key.
def scaled(x, y=3):
    for i in range(1):
        pass
    return x * y

assert scaled(2) == 6 and scaled(2, 4) == 8 and scaled(x=2, y=5) == 10 and scaled(y=1, x=2) == 2

# Effects make a function impure (never memoized).
counter = [0]
def impure(x):
    for i in range(1):
        pass
    counter[0] += 1
    return x

for _ in range(5):
    impure(1)
assert counter[0] == 5

def prints(x):
    for i in range(1):
        pass
    print(x)
    return x

assert prints('memo: printed once per call') == 'memo: printed once per call'

# Methods receive an object and are not cacheable; static methods may be.
class Box:
    def __init__(self, v):
        self.v = v
    def plus(self, x):
        for i in range(1):
            pass
        return x + 1
    @staticmethod
    def twice(x):
        for i in range(1):
            pass
        return x * 2

b = Box(1)
for i in range(100):
    assert b.plus(i) == i + 1
    assert Box.twice(i) == 2 * i

# More distinct arguments than the table holds: the limit only stops caching.
def square(x):
    for i in range(1):
        pass
    return x * x

for i in range(70000):
    assert square(i) == i * i
    assert square(i) == i * i

# Writes to builtin type namespaces invalidate cached results.
def read_tuple(i):
    p = (i, 2)
    for k in range(1):
        pass
    return p[0] + len(p)

for i in range(50):
    assert read_tuple(i) == i + 2
tuple_get = tuple.__getitem__
tuple.__getitem__ = lambda self, index: 50
assert read_tuple(3) == 52
tuple.__getitem__ = tuple_get
assert read_tuple(3) == 5

# A dependency replaced and collected must not be mistaken for a new object
# that happens to reuse its address.
def helper(x):
    return x + 1000

def via_helper(x):
    for i in range(1):
        pass
    return helper(x)

assert via_helper(1) == 1001
for round_ in range(5):
    exec('def helper(x):\n    return x + ' + str(round_), globals())
    gc.collect()
    assert via_helper(1) == 1 + round_, round_

# Generators and functions with *args are never memoized.
def gen(n):
    for i in range(n):
        yield i

assert list(gen(3)) == [0, 1, 2] and list(gen(3)) == [0, 1, 2]

def star(*args):
    for i in range(1):
        pass
    return len(args)

assert star(1) == 1 and star(1, 2) == 2
