import gc


class Node:
    pass


class Child(Node):
    pass


class Mapping(dict):
    pass


def minor():
    if hasattr(gc, 'collect_minor'):
        gc.collect_minor()
    else:
        gc.collect(0)


def graph(n):
    nodes = [Child() for i in range(n)]
    for i in range(n):
        node = nodes[i]
        node.next = nodes[(i + 1) % n]
        node.alias = nodes[(i + 17) % n]
        node.text = 'payload-' + str(i)
        node.data = node.text.encode()
        # Grow past inline shape storage, then delete an attribute.
        node.mapping = Mapping()
        node.mapping['owner'] = node
        node.mapping['payload'] = [node.text, node.data]
        node.mapping.extra = node.alias
        node.deleted = [i]
        del node.deleted
    return nodes


nodes = graph(3000)
gc.collect()
for generation in range(12):
    # Alternate full/full and minor/full: stale old mark bits must neither
    # retain dead cycles nor hide new children of surviving old objects.
    for i in range(len(nodes)):
        nodes[i].young = ['young-' + str(generation), i]
    if generation % 3 == 0:
        minor()
        minor()
    gc.collect()
    gc.collect()
    for i in range(len(nodes)):
        node = nodes[i]
        assert node.next is nodes[(i + 1) % len(nodes)]
        assert node.alias is nodes[(i + 17) % len(nodes)]
        assert node.text == 'payload-' + str(i)
        assert node.mapping['owner'] is node
        assert node.mapping['payload'] == [node.text, node.data]
        assert node.mapping.extra is node.alias
        assert node.young == ['young-' + str(generation), i]
        assert not hasattr(node, 'deleted')

# The inline scan is bounded even when a list reaches a very deep cyclic graph.
def deep_graph(n):
    head = Node()
    tail = head
    for i in range(n):
        tail.next = Node()
        tail = tail.next
    tail.next = head
    return [head]


chain = deep_graph(20000)
gc.collect()
cursor = chain[0]
for i in range(20001):
    cursor = cursor.next
assert cursor is chain[0]
chain = None
cursor = None
gc.collect()

# Consecutive explicit collections must reclaim newly unreachable objects,
# even without new allocations or an intervening minor collection.
node = None
nodes = None
assert gc.collect() >= 3000

for generation in range(8):
    nodes = graph(200)
    gc.collect()
    if generation % 2:
        minor()
    nodes = None
    assert gc.collect() >= 200

if hasattr(gc, 'untrack'):
    # gc.untrack() still suppresses recursive scanning; tracking again must
    # restore it even after old-generation marks have been retained.
    node = Node()
    child = Node()
    child.value = 'untracked-child'
    node.child = child
    roots = [node]
    gc.untrack(node)
    gc.collect()
    minor()
    assert child.value == 'untracked-child'
    gc.track(node)
    child = None
    gc.collect()
    assert roots[0].child.value == 'untracked-child'
    roots = None
    node = None
    gc.collect()
