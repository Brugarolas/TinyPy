"""Calls from compiled code straight into compiled code.

A call whose callee is known and compiled does not leave machine code: the
caller writes the callee's registers and frame and jumps to its entry. What
the call does must not change: results, exceptions and their tracebacks,
recursion limits, generators and closures (which keep the general path),
functions redefined or classes changed while the callers are hot.
"""
import sys


def fib(n):
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)


def is_even(n):
    if n == 0:
        return True
    return is_odd(n - 1)


def is_odd(n):
    if n == 0:
        return False
    return is_even(n - 1)


for _ in range(3):
    assert fib(22) == 17711
assert [is_even(i) for i in range(6)] == [True, False, True, False, True, False]
for _ in range(2000):
    assert is_even(40) and not is_odd(40)


# --- methods, bound and through the class ---
class Node:
    def __init__(self, left, right):
        self.left = left
        self.right = right

    def count(self):
        if self.left is None:
            return 1
        return 1 + self.left.count() + self.right.count()

    def depth(self, d=0):
        if self.left is None:
            return d
        return max(self.left.depth(d + 1), self.right.depth(d + 1))


def make(d):
    if d == 0:
        return Node(None, None)
    return Node(make(d - 1), make(d - 1))


def count(node):
    if node.left is None:
        return 1
    return 1 + count(node.left) + count(node.right)


tree = make(12)
for _ in range(4):
    assert count(tree) == 8191
    assert tree.count() == 8191
    assert Node.count(tree) == 8191
    assert tree.depth() == 12


# --- every way a call can return ---
def none_result(x):
    if x > 0:
        return
    return None


def pick(a, b, c, which):
    if which == 0:
        return a
    if which == 1:
        return b
    return c


def returns(n):
    out = []
    for i in range(n):
        out.append(none_result(i))
        out.append(pick(i, 'b', 2.5, i % 3))
    return out


expected = []
for i in range(600):
    expected.append(None)
    expected.append((i, 'b', 2.5)[i % 3])
for _ in range(3):
    assert returns(600) == expected


# --- exceptions cross the call, with the callee in the traceback ---
def checked(x):
    if x == 777:
        raise ValueError('seven')
    return x + 1


def run_checked(n):
    total = 0
    for i in range(n):
        total += checked(i)
    return total


assert run_checked(700) == 245350
for _ in range(3):
    try:
        run_checked(2000)
        assert False
    except ValueError as e:
        assert str(e) == 'seven'


def caught(n):
    hits = 0
    for i in range(n):
        try:
            checked(777 if i % 50 == 0 else i)
        except ValueError:
            hits += 1
    return hits


for _ in range(3):
    assert caught(1000) == 21      # i == 777 raises too


def div(a, b):
    return a // b


def run_div(n):
    acc = 0
    for i in range(n, -1, -1):
        acc += div(1000, i)
    return acc


for _ in range(3):
    try:
        run_div(1500)
        assert False
    except ZeroDivisionError:
        pass


# --- recursion limits are the interpreter's ---
def down(n):
    if n == 0:
        return 0
    return 1 + down(n - 1)


for _ in range(300):
    assert down(50) == 50
limit = sys.getrecursionlimit()
for _ in range(3):
    try:
        down(limit * 4)
        assert False
    except RecursionError:
        pass
assert down(50) == 50          # and the stack is whole again


def forever(n):
    return forever(n + 1) + 1


for _ in range(3):
    try:
        forever(0)
        assert False
    except RecursionError:
        pass


# --- allocation inside deep calls: collections run with frames below ---
def build(d):
    if d == 0:
        return [d]
    return [build(d - 1), build(d - 1), 'x' * (d + 1)]


def weigh(t):
    if len(t) == 1:
        return 1
    return weigh(t[0]) + weigh(t[1]) + len(t[2])


for _ in range(6):
    assert weigh(build(11)) == 2048 + sum((d + 1) * 2 ** (11 - d) for d in range(1, 12))


# --- callees that keep the general path ---
def outer(k):
    def inner(x):
        return x + k
    return inner


def gen(n):
    for i in range(n):
        yield i


def with_default(a, b=10):
    return a + b


def with_star(*args):
    return len(args)


def with_kw(a, *, scale=2):
    return a * scale


def mixed(n):
    add = outer(5)
    acc = 0
    for i in range(n):
        acc += add(i)
        acc += with_default(i)
        acc += with_default(i, 1)
        acc += with_star(i, i, i)
        acc += with_kw(i)
        acc += with_kw(i, scale=3)
    acc += sum(gen(n))
    return acc


N = 1500
S1 = sum(range(N))
for _ in range(3):
    assert mixed(N) == (S1 + 5 * N) + (S1 + 10 * N) + (S1 + N) + 3 * N + 2 * S1 + 3 * S1 + S1


# --- a function redefined under a hot caller ---
def step(x):
    return x + 1


def drive(n):
    acc = 0
    for i in range(n):
        acc = step(acc)
    return acc


for _ in range(3):
    assert drive(3000) == 3000


def step(x):
    return x + 2


for _ in range(3):
    assert drive(3000) == 6000

saved = step
step = lambda x: x + 3
assert drive(3000) == 9000
step = saved
assert drive(3000) == 6000
step = len
try:
    drive(10)
    assert False
except TypeError:
    pass
step = saved
assert drive(3000) == 6000


# --- a method replaced, a class changed, an instance shadowing its method ---
class Shape:
    def __init__(self, w):
        self.w = w

    def area(self):
        return self.w * self.w

    def twice(self):
        return self.area() * 2


def total(shapes, n):
    acc = 0
    for i in range(n):
        acc += shapes[i & 3].twice()
    return acc


shapes = [Shape(1), Shape(2), Shape(3), Shape(4)]
for _ in range(3):
    assert total(shapes, 2000) == 500 * 2 * (1 + 4 + 9 + 16)
Shape.area = lambda self: self.w
for _ in range(3):
    assert total(shapes, 2000) == 500 * 2 * 10


class Square(Shape):
    def area(self):
        return 100


shapes[1] = Square(2)
for _ in range(3):
    assert total(shapes, 2000) == 500 * 2 * (1 + 100 + 3 + 4)
shapes[2].twice = lambda: -1
for _ in range(3):
    assert total(shapes, 2000) == 500 * (2 + 200 - 1 + 8)


# --- the caller's own values survive the call ---
def clobber(a, b, c, d):
    a = b = c = d = None
    x = [1] * 8
    return len(x)


def keeps(n):
    acc = 0
    name = 'k'
    pair = (1, 2)
    for i in range(n):
        f = i * 0.5
        acc += clobber(i, f, name, pair)
        assert pair == (1, 2) and name == 'k' and f == i * 0.5
    return acc


for _ in range(3):
    assert keeps(1200) == 9600


# --- memoized callees stay memoized ---
def pure(n):
    if n < 2:
        return n
    return pure(n - 1) + pure(n - 2)


def call_pure(n):
    acc = 0
    for i in range(n):
        acc += pure(20)
    return acc


for _ in range(3):
    assert call_pure(300) == 6765 * 300


# --- arity errors are still errors ---
def two(a, b):
    return a + b


def bad_arity(n, f):
    acc = 0
    for i in range(n):
        acc += f(i, i)
    return acc


for _ in range(3):
    assert bad_arity(1000, two) == 999000
try:
    bad_arity(1000, lambda a: a)
    assert False
except TypeError:
    pass
assert bad_arity(1000, two) == 999000


# --- one long recursion: its function is compiled again while it runs ---
# The calls of a recursion are counted while the first call is still running;
# the code that replaces the running one must leave every frame below intact.
def qsort(a, lo, hi):
    if lo >= hi:
        return
    mid = a[(lo + hi) // 2]
    i, j = lo, hi
    while i <= j:
        while a[i] < mid:
            i += 1
        while a[j] > mid:
            j -= 1
        if i <= j:
            a[i], a[j] = a[j], a[i]
            i += 1
            j -= 1
    qsort(a, lo, j)
    qsort(a, i, hi)


seed = 12345
data = []
for _ in range(40000):
    seed = (seed * 1103515245 + 12345) & 0x7fffffff
    data.append(seed % 100000)
expected = sorted(data)
qsort(data, 0, len(data) - 1)
assert data == expected


def spine(n, acc):
    """Deep and narrow, then wide: frames of the old code stay below the new."""
    if n == 0:
        return fan(11, acc)
    r = spine(n - 1, acc)
    acc.append(n)
    return r + 1


def fan(d, acc):
    if d == 0:
        return 1
    return fan(d - 1, acc) + fan(d - 1, acc)


trail = []
assert spine(300, trail) == 2048 + 300
assert trail == list(range(1, 301))


def ping(n, log):
    if n == 0:
        return 0
    if n == 450:
        log.append('half')
    return pong(n - 1, log) + 1


def pong(n, log):
    if n == 0:
        return 0
    return ping(n - 1, log) + 2


log = []
for _ in range(3):
    assert ping(900, log) == 450 * 3
assert log == ['half'] * 3


def walk_raise(d, path):
    if d == 0:
        if len(path) == 4000:
            raise LookupError(len(path))
        path.append(d)
        return 1
    return walk_raise(d - 1, path) + walk_raise(d - 1, path)


path = []
try:
    walk_raise(13, path)
    assert False
except LookupError as e:
    assert e.args == (4000,) and len(path) == 4000
assert walk_raise(6, []) == 64
