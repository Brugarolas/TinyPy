# The truth of a value in memory inside native regions (JIT_OP_TRUTH):
# bool, int, float (NaN true, -0.0 false), None, lists, tuples and dicts by
# their length, instances of classes without __bool__ / __len__ (always
# true). The types come from the hot loop's frame; any other one, or a class
# that gains __bool__, goes back to the interpreter, which runs it.

class Plain:
    pass


class Sized:
    def __init__(self, n):
        self.n = n

    def __len__(self):
        return self.n


class Flag:
    def __init__(self, v):
        self.v = v

    def __bool__(self):
        return self.v


def count_true(xs, n):
    c = 0
    for i in range(n):
        if xs[i % len(xs)]:
            c += 1
    return c


def count_false(xs, n):
    c = 0
    for i in range(n):
        if not xs[i % len(xs)]:
            c += 1
    return c


def walk(head):
    n = 0
    node = head
    while node:
        n += 1
        node = node.next
    return n


class Node:
    def __init__(self, nxt):
        self.next = nxt


def attr_flag(o, n):
    c = 0
    for i in range(n):
        if o.flag:
            c += 1
    return c


class Holder:
    def __init__(self, flag):
        self.flag = flag


def or_value(xs, n):
    total = 0
    for i in range(n):
        total += (xs[i % len(xs)] or 7)
    return total


nan = float('nan')
basic = [True, False, 0, 1, -5, 0.0, -0.0, 2.5, nan, None]
sized = [[], [0], (), (1, 2), {}, {1: 2}]
objects = [Plain(), Plain()]

for _ in range(20):
    assert count_true(basic, 1000) == 500
    assert count_false(basic, 1000) == 500
    assert count_true(sized, 600) == 300
    assert count_true(objects, 100) == 100
    assert count_true([0, 1, 2, 3], 400) == 300
    assert or_value([0, 3, 0, 5], 400) == 100 * (7 + 3 + 7 + 5)

# Types the loop was not compiled for: the interpreter runs their __len__ / __bool__.
mixed = [True, 0, Sized(0), Sized(2), Flag(True), Flag(False), 'x', '']
for _ in range(5):
    assert count_true(mixed, 800) == 400

# A linked list ending in None: Node has neither __bool__ nor __len__.
chain = None
for _ in range(100):
    chain = Node(chain)
for _ in range(20):
    assert walk(chain) == 100

# A class that gains __bool__ after the loop was compiled.
for _ in range(20):
    assert attr_flag(Holder(Plain()), 100) == 100
Plain.__bool__ = lambda self: False
assert attr_flag(Holder(Plain()), 100) == 0
assert count_true(objects, 100) == 0
