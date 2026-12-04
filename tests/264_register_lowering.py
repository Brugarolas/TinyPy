# Shapes produced by the register lowering's peepholes: inverted loop
# branches, forwarded globals, call/attribute windows built in place and
# results reusing operand registers. Each must keep Python semantics.

# loop body ending in an `if` that leaves the loop (the branch is inverted)
def first_divisor(x):
    for i in range(2, x):
        if x % i == 0:
            return i
    return x

assert [first_divisor(n) for n in (2, 9, 15, 17, 49)] == [2, 3, 3, 17, 7]

# inverted float comparisons must keep NaN behavior (only the sense flips)
nan = float('nan')
def count_until_not_less(values, limit):
    n = 0
    for v in values:
        if not (v < limit):
            return n
        n += 1
    return -1

assert count_until_not_less([1.0, 2.0, nan, 0.5], 3.0) == 2
assert count_until_not_less([1.0, 2.0], 3.0) == -1

def count_while_ge(values, limit):
    n = 0
    for v in values:
        if v >= limit:
            n += 1
            continue
        break
    return n

assert count_while_ge([5.0, 4.0, nan, 9.0], 1.0) == 2

# while loops ending in an if/else whose else falls back to the header
def collatz(n):
    steps = 0
    while n != 1:
        if n % 2:
            n = 3 * n + 1
        else:
            n = n // 2
        steps += 1
    return steps

assert collatz(27) == 111

# module-level loops keep their variables global: a global stored and read
# back right away, including rebinding inside the body and nested loops
seen = []
for i in range(4):
    if i:
        seen.append(i)
    i = i * 10
    seen.append(i)
assert seen == [0, 1, 10, 2, 20, 3, 30], seen

grid = []
for row in range(3):
    for col in range(row):
        if col == row - 1:
            grid.append((row, col))
assert grid == [(1, 0), (2, 1)]

total = 0
for k in range(5):
    total = total + k
    total = total * 1
assert total == 10

# method calls on temporaries: the receiver register becomes the window base
class Box:
    def __init__(self, v):
        self.v = v
        self.inner = self
    def add(self, a, b=0):
        return self.v + a + b
    def chain(self):
        return self

b = Box(5)
assert Box(1).add(2) == 3
assert b.inner.inner.add(1, 2) == 8
assert b.chain().chain().add(b.v, b.add(1)) == 5 + 5 + 6

def call_mix(x, y):
    return [x.add(y - 1), x.add(y * 2, y + 1), (x.v - y) * (x.v + y)]

assert call_mix(Box(10), 3) == [12, 20, 91]

# attribute stores from temporaries and from self
class P:
    def __init__(self, a):
        self.a = a
        self.b = a + 1
    def bump(self, other):
        other.a = self.a + other.a
        self.b = other.a * 2
        return self.b

p, q = P(1), P(10)
assert p.bump(q) == 22 and q.a == 11 and p.b == 22

# results reusing operand registers, unary ops, f-strings and string building
def arith(a, b):
    c = -(a - b)
    d = not (a < b)
    e = ~(a + b)
    s = f"{a - b}:{c}:{d}:{e}:{a * b:>4}"
    return c, d, e, s

assert arith(3, 5) == (2, False, -9, "-2:2:False:-9:  15")

def iterate_temp(xs):
    out = []
    for v in iter(list(xs)):
        out.append(v * 2)
    return out

assert iterate_temp((1, 2, 3)) == [2, 4, 6]

# a value used twice (DUP) across a call window
def dup_args(f, x):
    y = x + 1
    return f(y, y, y + y)

assert dup_args(lambda a, b, c: (a, b, c), 1) == (2, 2, 4)

print('ok')
