"""A function that calls itself is compiled a second time as a routine without a frame (a fast body): its results,
what it writes, where it stops when a check fails half way, the exceptions that pass through it and their tracebacks
must be those of the calls."""
import sys
import traceback

# The reference implementation folds repeated lines of a traceback into a count.
EVERY_LINE = not hasattr(sys, 'implementation')


class Node:
    def __init__(self, value, left, right):
        self.value = value
        self.left = left
        self.right = right
        self.hash = None
        self.seen = 0

    # writes as it goes, returns nothing
    def cal_hash(self):
        if self.hash == None:
            if self.value != None:
                self.hash = self.value
            elif self.left and self.right:
                self.left.cal_hash()
                self.right.cal_hash()
                self.hash = self.left.get_hash() + self.right.get_hash()

    def get_hash(self):
        if self.hash == None:
            return -1
        else:
            return self.hash

    # returns a truth value through two calls
    def check(self):
        if self.hash != None:
            if self.value != None:
                return True
            elif self.left and self.right:
                return self.left.check() and self.right.check()
        return False

    # returns a number; no writes
    def total(self):
        if self.value != None:
            return self.value
        return self.left.total() + self.right.total()

    # an argument that changes on the way down, a write before and after the calls
    def mark(self, depth):
        self.seen = depth
        if self.value != None:
            return depth
        depth = depth + 1
        a = self.left.mark(depth)
        b = self.right.mark(depth)
        self.seen = self.seen + a + b
        if a > b:
            return a
        return b

    # arguments in another order below, and one that is the result of a call
    def weigh(self, a, b):
        if self.value != None:
            return a * 2 + b
        x = self.left.weigh(b, a + 1)
        return self.right.weigh(x, b) + self.left.weigh(1, x)

    def count(self):
        if self.value != None:
            return 1
        return 1 + self.left.count() + self.right.count()


def make(d, leaf=1):
    if d > 0:
        d -= 1
        return Node(None, make(d, leaf), make(d, leaf))
    return Node(leaf, None, None)


# What the recursions compute, worked out with a loop and a list (nothing here calls itself, so nothing here is a fast
# body); a node of another class answers through its own methods, as in the recursion.
def post_order(root):
    order, stack = [], [root]
    while stack:
        node = stack.pop()
        order.append(node)
        if type(node) is Node and node.value == None and node.left and node.right:
            stack.append(node.left)
            stack.append(node.right)
    order.reverse()
    return order


def reference_cal_hash(root):
    stack = [(root, 0)]
    while stack:
        node, stage = stack.pop()
        if type(node) is not Node:
            node.cal_hash()
        elif stage == 1:
            node.hash = node.left.get_hash() + node.right.get_hash()
        elif node.hash == None:
            if node.value != None:
                node.hash = node.value
            elif node.left and node.right:
                stack.append((node, 1))
                stack.append((node.right, 0))
                stack.append((node.left, 0))


def reference_total(root):
    result = {}
    for node in post_order(root):
        if type(node) is not Node:
            result[id(node)] = node.total()
        elif node.value != None:
            result[id(node)] = node.value
        else:
            result[id(node)] = result[id(node.left)] + result[id(node.right)]
    return result[id(root)]


def reference_check(root):
    stack = [root]
    while stack:
        node = stack.pop()
        if node.hash == None:
            return False
        if node.value != None:
            continue
        if not (node.left and node.right):
            return False
        stack.append(node.left)
        stack.append(node.right)
    return True


def hashes(root):
    out, stack = [], [root]
    while stack:
        node = stack.pop()
        out.append(node.hash)
        if node.right:
            stack.append(node.right)
        if node.left:
            stack.append(node.left)
    return out


def reference_weigh(root, a, b):
    # an explicit stack of (node, a, b, stage, x, first)
    stack = [[root, a, b, 0, 0, 0]]
    value = None
    while stack:
        frame = stack[-1]
        node = frame[0]
        if node.value != None:
            value = frame[1] * 2 + frame[2]
            stack.pop()
        elif frame[3] == 0:
            frame[3] = 1
            stack.append([node.left, frame[2], frame[1] + 1, 0, 0, 0])
        elif frame[3] == 1:
            frame[4] = value
            frame[3] = 2
            stack.append([node.right, value, frame[2], 0, 0, 0])
        elif frame[3] == 2:
            frame[5] = value
            frame[3] = 3
            stack.append([node.left, 1, frame[4], 0, 0, 0])
        else:
            value = frame[5] + value
            stack.pop()
    return value


def reference_mark(root, depth):
    best, stack = depth, [(root, depth)]
    while stack:
        node, d = stack.pop()
        if node.value != None:
            if d > best:
                best = d
        else:
            stack.append((node.left, d + 1))
            stack.append((node.right, d + 1))
    return best


def shape_of(root):
    # the tree as nested tuples, for comparing two builds
    out, stack = [], [root]
    while stack:
        node = stack.pop()
        if node is None:
            out.append(None)
            continue
        out.append((type(node).__name__, node.value, node.hash, node.seen))
        stack.append(node.right)
        stack.append(node.left)
    return out


def reference_make(d, leaf=1):
    if d == 0:
        return Node(leaf, None, None)
    level = [Node(leaf, None, None) for k in range(2 ** d)]
    while len(level) > 1:
        level = [Node(None, level[k], level[k + 1]) for k in range(0, len(level), 2)]
    return level[0]


ROUNDS = 6

# --- plain results -------------------------------------------------------------------------------------------------
for r in range(ROUNDS):
    t = make(9)
    assert t.check() is False
    t.cal_hash()
    assert t.get_hash() == 512 and t.hash == 512 and t.left.hash == 256 and t.left.left.right.hash == 64
    assert t.check() is True
    assert t.total() == 512 and t.count() == 1023
    assert t.mark(0) == 9 and t.seen == 18 and t.left.seen == 1 + 18 and t.left.left.left.seen == 3 + 18
    t.cal_hash()                        # everything is there: one test and back
    assert t.hash == 512

small = make(6)
for r in range(ROUNDS * 4):
    assert small.weigh(r, 3) == reference_weigh(small, r, 3)
    assert small.mark(r) == reference_mark(small, r)

# --- a value of another kind half way down: the body stops there and the interpreter goes on -------------------------
def odd_tree():
    t = make(8)
    t.left.right.left.value = 2.5       # a node that says it is a leaf, with a float: floats from there up
    t.right.left.hash = 1000            # a subtree already done
    return t


for r in range(ROUNDS):
    t, u = odd_tree(), odd_tree()
    t.cal_hash()
    reference_cal_hash(u)
    assert hashes(t) == hashes(u) and type(t.hash) is float and t.right.hash == 1064
    assert t.check() is reference_check(u)
    assert t.total() == reference_total(u) and type(t.total()) is float

for r in range(ROUNDS):
    t = make(7)
    t.right.right.left = None           # a node with one child: neither a leaf nor whole
    t.cal_hash()
    assert t.hash == -1 + 64 + 32 and t.left.hash == 64 and t.right.left.hash == 32 and t.right.right.hash == None
    assert t.right.right.right.hash == None
    assert t.check() is False and t.left.check() is True


class Strange(Node):
    def get_hash(self):
        return 'x'


for r in range(ROUNDS):
    t = make(7)
    t.left.left = Strange('q', None, None)     # another class in the tree: another shape, another method
    t.left.left.cal_hash()
    try:
        t.cal_hash()
        raise AssertionError('int + str went through')
    except TypeError:
        pass
    assert t.hash == None and t.left.hash == None and t.right.hash == None and t.left.right.hash == 32


# --- an exception from the bottom: every frame it passes has its line ----------------------------------------------------
class Broken(Node):
    def cal_hash(self):
        raise KeyError('bottom')

    def total(self):
        return self.missing


for r in range(ROUNDS):
    t = make(8)
    cursor = t
    for k in range(5):
        cursor = cursor.right
    cursor.left = Broken(None, None, None)
    try:
        t.cal_hash()
        raise AssertionError('no exception')
    except KeyError:
        text = traceback.format_exc()
    if EVERY_LINE:
        assert text.count('self.right.cal_hash()') == 5 and text.count('self.left.cal_hash()') == 1, text
    assert text.count("raise KeyError('bottom')") == 1
    assert t.hash == None and t.left.hash == 128 and t.right.left.hash == 64 and cursor.hash == None
    assert cursor.right.hash == None
    try:
        t.total()
        raise AssertionError('no exception')
    except AttributeError:
        text = traceback.format_exc()
    if EVERY_LINE:
        assert text.count('return self.left.total() + self.right.total()') == 6, text
    assert text.count('return self.missing') == 1


# --- deeper than the limit: RecursionError, and everything still works after it ---------------------------------------
def chain(n):
    node = Node(1, None, None)
    for k in range(n):
        node = Node(None, Node(1, None, None), node)
    return node


for r in range(3):
    assert chain(300).total() == 301 and chain(300).count() == 601
    limit = sys.getrecursionlimit()
    deep = chain(limit + 50)
    for method in (deep.total, deep.count, deep.cal_hash):
        try:
            method()
            raise AssertionError('no RecursionError')
        except RecursionError:
            pass
    assert chain(200).total() == 201


# --- the class changes while the recursion runs -----------------------------------------------------------------------
class Shifty(Node):
    def total(self):
        Node.total = replaced_total
        return 100


def replaced_total(self):
    if self.value != None:
        return 1000
    return self.left.total() + self.right.total()


original_total = Node.total
for r in range(ROUNDS):
    t = make(6)
    assert t.total() == 64
    t.left.left.left = Shifty(None, None, None)
    # Shifty is met first; every leaf read after it goes through the new method, whose frames were looked up after
    # the change; the frames already running finish as they are
    got = t.total()
    Node.total = original_total
    assert got == 100 + 56 * 1000, got
    assert t.right.total() == 32


# --- an attribute appears: the shape the body knew is gone ------------------------------------------------------------
for r in range(ROUNDS):
    t = make(6)
    t.right.left.extra = 'new'
    t.right.left.left.right.extra = 5
    t.cal_hash()
    assert t.hash == 64 and t.check() is True and t.total() == 64 and t.count() == 127 and t.mark(1) == 7


# --- deleted, then read ------------------------------------------------------------------------------------------------
for r in range(ROUNDS):
    t = make(5)
    del t.left.right.value
    try:
        t.total()
        raise AssertionError('no AttributeError')
    except AttributeError:
        pass
    t.left.right.value = None
    assert t.total() == 32


# --- big numbers: the sum leaves the machine word -----------------------------------------------------------------------
for r in range(ROUNDS):
    t = make(6, 2 ** 61)
    assert t.total() == 2 ** 67
    t.cal_hash()
    assert t.hash == 2 ** 67 and t.left.left.left.left.hash == 2 ** 63 and t.left.left.left.left.left.hash == 2 ** 62
    assert t.left.left.left.left.left.left.hash == 2 ** 61


# --- collections while the recursion is suspended in many frames ---------------------------------------------------------
class Greedy(Node):
    def total(self):
        junk = [[i, str(i)] for i in range(300)]
        return len(junk) + self.value


def greedy_tree():
    t = make(8)
    cursor = t
    for k in range(6):
        cursor.left.left = Greedy(k, None, None)
        cursor = cursor.right
    cursor.right = Greedy(6, None, None)
    return t


for r in range(ROUNDS):
    t = greedy_tree()
    assert t.total() == reference_total(greedy_tree())

# --- plain functions: the callee is a global, the argument a number, the result an instance ---------------------------
def build(d, leaf):
    if d > 0:
        d -= 1
        return Node(None, build(d, leaf), build(d, leaf))
    return Node(leaf, None, None)


def count_leaves(node):
    if node.value != None:
        return 1
    return count_leaves(node.left) + count_leaves(node.right)


def height(node, sofar):
    if node.value != None:
        return sofar
    a = height(node.left, sofar + 1)
    b = height(node.right, sofar + 1)
    if a > b:
        return a
    return b


for r in range(ROUNDS):
    for d in (0, 1, 5, 9):
        t = build(d, r)
        assert shape_of(t) == shape_of(reference_make(d, r))
        assert count_leaves(t) == 2 ** d and height(t, 3) == d + 3
    t = build(11, 2)                    # more than a block of the allocator, several times
    assert count_leaves(t) == 2048 and t.total() == 4096

assert build(3, 2.5).total() == 20.0 and build(2, 'ab').left.right.value == 'ab'    # other kinds of leaves
for bad in (None, 'x', [1]):
    try:
        build(bad, 1)
        raise AssertionError('a depth that cannot be compared')
    except TypeError:
        pass


# the global the body calls is rebound while the recursion runs, then put back
def other_count(node):
    return 500


class Swapper(Node):
    pass


def swapping_count(node):
    global count_leaves
    if type(node) is Swapper:
        count_leaves = other_count
        return 7
    if node.value != None:
        return 1
    return count_leaves(node.left) + count_leaves(node.right)


plain_count = count_leaves
for r in range(ROUNDS):
    t = build(5, 1)
    assert count_leaves(t) == 32
    t.left.left = Swapper(1, None, None)
    count_leaves = swapping_count
    got = count_leaves(t)
    count_leaves = plain_count
    # the swapper is the first leaf-like node met on the left; every call made after it goes to other_count
    assert got == 7 + 500 + 500, got
    assert count_leaves(t.right) == 16


# the class the body builds changes: another __init__, then an attribute that makes instances bigger
def node_init(self, value, left, right):
    self.value = value
    self.left = left
    self.right = right
    self.hash = None
    self.seen = 0


original_init = Node.__init__
for r in range(3):
    assert count_leaves(build(6, 1)) == 64


    def loud_init(self, value, left, right):
        original_init(self, value, left, right)
        self.seen = 'loud'


    Node.__init__ = loud_init
    t = build(4, 1)
    assert t.seen == 'loud' and t.left.right.seen == 'loud' and count_leaves(t) == 16
    Node.__init__ = original_init
    t = build(4, 1)
    assert t.seen == 0 and count_leaves(t) == 16

# a global that goes away under the recursion
def fragile(d):
    if d > 0:
        return fragile(d - 1) + helper_value
    return 0


helper_value = 2
for r in range(ROUNDS):
    assert fragile(40) == 80
del helper_value
try:
    fragile(5)
    raise AssertionError('the global is gone')
except NameError:
    pass
helper_value = 3
assert fragile(40) == 120

# deep recursion through plain functions that build: up to the limit and past it
def tower(d):
    if d > 0:
        return Node(None, None, tower(d - 1))
    return Node(0, None, None)


def tower_height(node):
    if node.value != None:
        return 0
    return 1 + tower_height(node.right)


for r in range(3):
    limit = sys.getrecursionlimit()
    assert tower_height(tower(limit - 200)) == limit - 200
    try:
        tower(limit + 100)
        raise AssertionError('no RecursionError')
    except RecursionError:
        pass
    assert tower_height(tower(50)) == 50

# a parameter is assigned to, then an instance is built, then the body finds something it does not know: whoever
# finishes the call must not start it again with the value the parameter has by then
class Bonus:
    def __init__(self, value):
        self.value = value


class OtherBonus:
    def __init__(self, value):
        self.first = 0
        self.value = value


def stepped(d, tag, extra):
    if d > 0:
        d = d - 1
        node = Node(tag, None, None)
        bonus = extra.value
        node.left = stepped(d, tag, extra)
        node.seen = bonus + d
        return node
    return Node(tag, None, None)


def reference_stepped(d, tag, extra):
    nodes = []
    while d > 0:
        d = d - 1
        node = Node(tag, None, None)
        node.seen = extra.value + d
        nodes.append(node)
    last = Node(tag, None, None)
    for node in reversed(nodes):
        node.left = last
        last = node
    return last


for r in range(ROUNDS * 3):
    assert shape_of(stepped(9, r, Bonus(10))) == shape_of(reference_stepped(9, r, Bonus(10)))
for r in range(ROUNDS):
    # another class (another shape), then a float in the field: the checks fail after the parameter was changed
    assert shape_of(stepped(9, r, OtherBonus(10))) == shape_of(reference_stepped(9, r, OtherBonus(10)))
    assert shape_of(stepped(9, r, Bonus(0.5))) == shape_of(reference_stepped(9, r, Bonus(0.5)))
    assert shape_of(stepped(9, r, Bonus(10))) == shape_of(reference_stepped(9, r, Bonus(10)))


# tracing switched on in the middle of a recursion: the calls made from then on are reported
def traced_total(node, events):
    if node.value != None:
        if node.value == 2:
            sys.settrace(lambda frame, event, arg: events.append(event) and None)
        return node.value
    return traced_total(node.left, events) + traced_total(node.right, events)


if hasattr(sys, 'settrace') and EVERY_LINE:
    for r in range(ROUNDS):
        t = build(6, 1)
        assert traced_total(t, []) == 64
        t.left.right.left.left.left.left.value = 2
        events = []
        got = traced_total(t, events)
        sys.settrace(None)
        assert got == 65
        assert len(events) > 20, len(events)       # the rest of the walk ran traced

print('fast bodies ok')
