"""`== None` and `!= None` inside small methods that compiled callers expand in line.

The callers have no loop of their own (a recursion, as in merkletrees) or call
the method from one. The answer must follow the class as it is at each moment.
"""


class Node:
    def __init__(self, value, left=None, right=None):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None

    def get(self):
        if self.hash == None:
            return -1
        else:
            return self.hash

    def known(self):
        if self.hash != None:
            return 1
        return 0

    def known_reversed(self):
        if None != self.hash:
            return 1
        return 0


def make(d):
    if d > 0:
        return Node(None, make(d - 1), make(d - 1))
    return Node(1)


def total(node):
    if node.left is None:
        return node.get() + 10 * node.known() + 100 * node.known_reversed()
    return total(node.left) + total(node.right) + node.get() + 10 * node.known() + 100 * node.known_reversed()


def fill(node, value):
    node.hash = value
    if node.left is not None:
        fill(node.left, value)
        fill(node.right, value)


tree = make(7)
NODES = 2 ** 8 - 1

for _ in range(20):
    assert total(tree) == -NODES
fill(tree, 0)
for _ in range(20):
    assert total(tree) == 110 * NODES
fill(tree, 2.5)
for _ in range(20):
    assert total(tree) == 112.5 * NODES
fill(tree, True)
for _ in range(20):
    assert total(tree) == 111 * NODES
fill(tree, None)
for _ in range(20):
    assert total(tree) == -NODES


# The field holds an instance: object's equality first, then the class's own.
class Plain:
    pass


class Never:
    def __eq__(self, other):
        return True

    def __ne__(self, other):
        return False


def look(node):
    return (node.get(), node.known(), node.known_reversed())


def many(node, n):
    last = None
    for _ in range(n):
        last = look(node)
    return last


leaf = Node(1)
plain = Plain()
leaf.hash = plain
got = many(leaf, 2000)
assert got[0] is plain and got[1:] == (1, 1)

never = Never()
leaf.hash = never
assert many(leaf, 2000) == (-1, 0, 0)

leaf.hash = 'text'
assert many(leaf, 2000) == ('text', 1, 1)
leaf.hash = [1]
assert many(leaf, 2000) == ([1], 1, 1)

# Equality added to the class, and removed, while the callers are compiled.
leaf.hash = plain
assert many(leaf, 2000)[1:] == (1, 1)
Plain.__eq__ = lambda self, other: True
assert many(leaf, 2000)[0] == -1
del Plain.__eq__
got = many(leaf, 2000)
assert got[0] is plain and got[1:] == (1, 1)
