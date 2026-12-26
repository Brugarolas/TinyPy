# Fields that meet a second type after the code using them was compiled: a
# reference then None, a setter fed strings, a constructor given other
# arguments. Each loop is first run long enough to be compiled while every
# field has held one type only.

class Node:
    def __init__(self, value, parent):
        self.value = value
        self.parent = parent
        self.hits = 0

    def set_value(self, v):
        self.value = v


def relink(nodes, parents, n):
    s = 0
    for i in range(n):
        node = nodes[i & 7]
        node.parent = parents[i & 7]
        s += node.hits
    return s


def assign(nodes, values, n):
    for i in range(n):
        nodes[i & 7].set_value(values[i & 7])
    return nodes[3].value


def build(out, values, parents, n):
    for i in range(n):
        out[i & 7] = Node(values[i & 7], parents[i & 7])
    return out[5].value


roots = [Node(k, 0) for k in range(8)]
for r in roots:
    r.parent = r
nodes = [Node(k, roots[k]) for k in range(8)]
ints = [1, 2, 3, 4, 5, 6, 7, None]
ints[7] = 8
words = ['a', 'b', 'c', 'd', 'e', 'f', 'g', None]
out = [None] * 8

relink(nodes, roots, 20000)
assign(nodes, ints, 20000)
build(out, ints, roots, 20000)

mixed = list(roots)
mixed[3] = None
mixed[5] = 7
assert relink(nodes, mixed, 600000) == 0
assert assign(nodes, words, 600000) == 'd'
assert build(out, words, mixed, 600000) == 'f'
assert nodes[3].parent is None and nodes[5].parent == 7
