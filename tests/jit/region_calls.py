# Python calls inlined into native loop regions: every guard failure redoes
# the whole call in the interpreter.


def add(a, b):
    return a + b


def expression(x, y):
    a = x + y
    b = x - y
    return a * b - (a + b)


def nothing(a, b, c):
    pass


total = 0
for i in range(30000):
    total = add(total, i)
assert total == sum(range(30000))


def calculate(n):
    result = 0
    for i in range(n):
        result += expression(i & 255, 2)
    return result


for _ in range(20):
    assert calculate(2560) == sum([((i & 255) + 2) * ((i & 255) - 2) - 2 * (i & 255) for i in range(2560)])

for i in range(30000):
    nothing(1, 2, 3)
assert i == 29999


# Overflow inside the callee: the interpreter's call gives the big result.
def mul(a, b):
    return a * b


def products(n, base):
    out = 0
    for i in range(n):
        out = mul(base, i)
    return out


for _ in range(20):
    assert products(1000, 3) == 2997
assert products(1000, 2 ** 62) == 2 ** 62 * 999

# Arguments of another type: the call runs in the interpreter.
values = [1] * 2000 + [1.5] * 10 + [2] * 2000
acc = 0
for v in values:
    acc = add(acc, v)
assert acc == 2000 + 15.0 + 4000


# The function rebound while the loop runs (from a call in its body).
def first(x):
    return x + 1


def second(x):
    return x + 100


def swap(k):
    global step_fn
    if k == 5000:
        step_fn = second


step_fn = first
s = 0
for k in range(10000):
    s = step_fn(s)
    swap(k)
assert s == 5001 + 4999 * 100

# Rebound between runs of the same loop.
step_fn = first
s = 0
for k in range(10000):
    s = step_fn(s)
assert s == 10000
step_fn = second
s = 0
for k in range(10000):
    s = step_fn(s)
assert s == 1000000


# A None result that is used keeps the call.
def maybe(x):
    pass


nones = 0
for k in range(10000):
    r = maybe(k)
    if r is None:
        nones += 1
assert nones == 10000

# An exception while computing the arguments.
done = 0
try:
    for k in range(10000):
        done = add(done, 100 // (k - 7000))
    assert False
except ZeroDivisionError:
    pass
assert done == sum([100 // (k - 7000) for k in range(7000)])


# Methods: patched classes, shadowing instance attributes, other receivers.
class Counter:
    def increment(self, value):
        return value + 1


class Other:
    def increment(self, value):
        return value + 10


def count(counter, n):
    t = 0
    for i in range(n):
        t = counter.increment(t)
    return t


c = Counter()
for _ in range(20):
    assert count(c, 1000) == 1000
assert count(Other(), 1000) == 10000


def patched(self, value):
    return value + 2


def patch(k):
    if k == 500:
        Counter.increment = patched


def count_patched(counter, n):
    t = 0
    for i in range(n):
        t = counter.increment(t)
        patch(i)
    return t


assert count_patched(Counter(), 1000) == 501 + 499 * 2
del Counter.increment


def plus_one(self, value):
    return value + 1


Counter.increment = plus_one
assert count(c, 1000) == 1000
c.increment = lambda value: value + 5
assert count(c, 1000) == 5000
del c.increment
assert count(c, 1000) == 1000


# Module-level method calls on a global receiver.
class A:
    def f(self, a, b, c):
        pass

    def g(self, x):
        return x * 2


a = A()
z = 0
for i in range(20000):
    a.f(1, 2, 3)
    z = a.g(i)
assert z == 39998


# Inlined calls deep in the recursion: the limit is still reported.
def deep(n):
    t = 0
    for i in range(50):
        t = add(t, i)
    return deep(n + 1) + t


try:
    deep(0)
    assert False
except RecursionError:
    pass

print("region_calls ok")
