# Non-speculative HIR regression tests. Run with both JIT configurations.

def swap(a, b):
    a, b = b, a
    return a, b


def unpack_literals():
    a, b, c = 1, 2, 3
    d, e = [4, 5]
    return a, b, c, d, e


assert swap(13, 29) == (29, 13)
assert unpack_literals() == (1, 2, 3, 4, 5)

# Preserve evaluation order and object identity.
seen = []


def value(x):
    seen.append(x)
    return [x]


def ordered():
    a, b = value(1), value(2)
    return a, b


a, b = ordered()
assert seen == [1, 2]
assert a == [1] and b == [2]
assert a is not b

x = []
a, b = x, x
assert a is x and b is x

# An escaping aggregate must remain a real object.
def escape(a, b):
    return [a, b]


p = escape(3, 4)
p[0] = 9
assert p == [9, 4]

# Both length mismatches and user-defined unpacking must stay on the generic path.
raised = False
try:
    a, b = [1]
except ValueError:
    raised = True
assert raised, 'short unpack did not raise'

raised = False
try:
    a, b = [1, 2, 3]
except ValueError:
    raised = True
assert raised, 'long unpack did not raise'


class Iterable:
    def __iter__(self):
        yield 10
        yield 20


a, b = Iterable()
assert (a, b) == (10, 20)

# A starred target is not a fixed-size projection.
a, *tail = [1, 2, 3]
assert a == 1 and tail == [2, 3]

# Exercise branches, loop backedges and the JIT entry thresholds.
def loop(n):
    a, b = 1, 2
    for i in range(n):
        if i % 2 == 0:
            a, b = b, a
        else:
            a, b = [b, a]
    return a, b


assert loop(101) == (2, 1)
assert loop(100) == (1, 2)

# Ensure earlier target assignments do not modify later RHS values.
class Box:
    pass


obj = Box()
obj.x = 7
a = 11
obj.x, a = a, obj.x
assert obj.x == 11 and a == 7
print('HIR scalarization: ok')
