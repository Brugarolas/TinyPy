"""Calls without a frame (fast bodies in the JIT), from every kind of caller: a function no call site inlines,
functions that call each other, loops that call (over a list, a tuple, a range, a while), exceptions through
activations of several functions, functions called from C (sort keys, comparisons, hashes), a call site that sees
several classes, a branch that had never run when the function was compiled, things a frameless body leaves to the
interpreter (super(), locals(), star arguments, generators), collections under suspended activations.
The expected results are CPython's (tools: the body run there once, the list below printed)."""
import sys
import traceback

OUT = []

def names_of(e):
    # (name and line by position: the entries are plain tuples here)
    return [(f[2], f[1] - BASE) for f in traceback.extract_tb(e.__traceback__)]

def here():
    try:
        raise ValueError
    except ValueError as e:
        return traceback.extract_tb(e.__traceback__)[0][1]

BASE = here()


# ---- 1. a function no call site inlines (branches too deep), called from a loop
def classify(x):
    if x < 10:
        return 1
    if x < 100:
        return 2
    if x < 1000:
        return 3
    if x < 10000:
        return 4
    if x % 3 == 0:
        return 5
    if x % 5 == 0:
        return 6
    if x % 7 == 0:
        return 7
    return 8

def use_classify(n, scale):
    t = 0
    i = 0
    while i < n:
        t += classify(i * scale)
        i += 1
    return t

OUT.append(use_classify(4000, 37))
OUT.append(use_classify(300, 10 ** 25))        # integers that left the machine word
OUT.append(use_classify(300, 2.5))             # floats where it saw ints
try:
    use_classify(5, 'ab')
except TypeError:
    OUT.append('classify: TypeError')
OUT.append(use_classify(4000, 37))


# ---- 2. functions that call each other, with writes before the calls
class Expr:
    def __init__(self, op, l, r, v):
        self.op = op
        self.l = l
        self.r = r
        self.v = v
        self.seen = 0

class Ev:
    def __init__(self):
        self.nodes = 0
        self.depth = 0
        self.deepest = 0

    def ev(self, e):
        self.nodes += 1
        e.seen += 1
        if e.op == 0:
            return e.v
        if e.op == 1:
            return self.add(e)
        return self.mul(e)

    def add(self, e):
        self.depth += 1
        if self.depth > self.deepest:
            self.deepest = self.depth
        r = self.ev(e.l) + self.ev(e.r)
        self.depth -= 1
        return r

    def mul(self, e):
        self.depth += 1
        if self.depth > self.deepest:
            self.deepest = self.depth
        r = self.ev(e.l) * self.ev(e.r) % 1000003
        self.depth -= 1
        return r

def tree(d, k):
    # built with a stack: nothing here is the code under test
    root = Expr(1, None, None, 0)
    work = [(root, d, k)]
    while work:
        node, depth, key = work.pop()
        if depth == 0:
            node.op = 0
            node.v = key % 7 + 1
            continue
        node.op = 1 + (depth + key) % 2
        node.l = Expr(0, None, None, 0)
        node.r = Expr(0, None, None, 0)
        work.append((node.l, depth - 1, key * 2))
        work.append((node.r, depth - 1, key * 2 + 1))
    return root

def all_nodes(root):
    out, work = [], [root]
    while work:
        n = work.pop()
        out.append(n)
        if n.op != 0:
            work.append(n.r)
            work.append(n.l)
    return out

root = tree(10, 1)
ev = Ev()
s = 0
for _ in range(40):
    s += ev.ev(root)
OUT.append((s, ev.nodes, ev.depth, ev.deepest, root.seen))

nodes = all_nodes(root)
leaves = [n for n in nodes if n.op == 0]
# a value of another kind half way down
leaves[100].v = 2.5
OUT.append(ev.ev(root))
leaves[100].v = 10 ** 40
OUT.append(ev.ev(root))
leaves[100].v = 'x'
try:
    ev.ev(root)
except TypeError as e:
    names = names_of(e)
    # (the innermost entries: a traceback keeps a bounded number of them here)
    OUT.append(('TypeError', len(names) >= 7, names[-6:], ev.depth))
ev.depth = 0
leaves[100].v = 3
# an operation the classes do not know
inner = [n for n in nodes if n.op != 0]
inner[37].op = 9
OUT.append(ev.ev(root))
inner[37].op = 1
# one of the functions replaced while the evaluation runs
calls = []
old_add = Ev.add
def counted_add(self, e):
    calls.append(1)
    return old_add(self, e)
OUT.append(ev.ev(root))
Ev.add = counted_add
OUT.append((ev.ev(root), len(calls)))
Ev.add = old_add
OUT.append((ev.ev(root), len(calls), ev.depth))


# ---- 3. plain functions that call each other; the global rebound
def even(n):
    if n == 0:
        return 1
    return odd(n - 1) + 1

def odd(n):
    if n == 0:
        return 0
    return even(n - 1) + 2

def parity(n):
    t = 0
    for i in range(n):
        t += even(i % 40) + odd(i % 13)
    return t

OUT.append(parity(3000))
def other_odd(n):
    return -n
keep_odd = odd
odd = other_odd
OUT.append(parity(300))
odd = keep_odd
OUT.append(parity(300))
sys.setrecursionlimit(400)
try:
    even(100000)
except RecursionError:
    OUT.append('RecursionError')
OUT.append(even(300))
sys.setrecursionlimit(1000)


# ---- 4. loops that call: children in a list, a tuple, a range, a while
class Node:
    def __init__(self, v):
        self.v = v
        self.kids = []
        self.pair = ()
        self.mark = 0

    def size(self):
        n = 1
        for k in self.kids:
            n += k.size()
        return n

    def total(self):
        t = self.v
        for k in self.kids:
            t += k.total()
        return t

    def both(self):
        t = self.v
        for k in self.pair:
            t += k.both()
        return t

    def touch(self, level):
        self.mark += level
        for k in self.kids:
            k.touch(level + 1)

    def first_big(self, limit):
        for k in self.kids:
            if k.v > limit:
                return k.v
            r = k.first_big(limit)
            if r is not None:
                return r
        return None

    def ranged(self, n):
        t = 0
        for i in range(n):
            t += self.pick(i)
        return t

    def pick(self, i):
        if i < len(self.kids):
            return self.kids[i].ranged(i) + 1
        return self.v

    def countdown(self, n):
        t = 0
        while n > 0:
            t += self.step(n)
            n -= 1
        return t

    def step(self, n):
        self.mark += 1
        if n % 3 == 0 and n > 1:
            return self.countdown(n // 3)
        return n

def grow(depth, fan):
    root = Node(depth)
    work = [(root, depth)]
    count = 0
    while work:
        node, d = work.pop()
        if d == 0:
            continue
        for i in range(fan):
            count += 1
            k = Node(d * 10 + i + count % 3)
            node.kids.append(k)
            work.append((k, d - 1))
        node.pair = (node.kids[0], node.kids[-1])
    return root

def every(root):
    out, work = [], [root]
    while work:
        n = work.pop()
        out.append(n)
        for k in n.kids:
            work.append(k)
    return out

top = grow(6, 3)
flat = every(top)
r = []
for _ in range(30):
    r = [top.size(), top.total(), top.both(), top.first_big(58), top.ranged(3), top.countdown(40)]
OUT.append(r)
for _ in range(20):
    top.touch(1)
OUT.append(sum(n.mark for n in flat))

# the list changed by the callee while the loop runs over it
class Grower(Node):
    def size(self):
        return 1

class Sprout(Node):
    def __init__(self, owner):
        Node.__init__(self, 1)
        self.owner = owner
        self.left = 3

    def size(self):
        if self.left > 0:
            self.left -= 1
            self.owner.kids.append(Grower(7))
        return 1

host = Node(0)
host.kids.append(Sprout(host))
host.kids.append(Node(2))
OUT.append((host.size(), len(host.kids)))
OUT.append((host.size(), len(host.kids)))

# a total that changes type on the way, and one that fails
flat[50].v = 0.5
OUT.append(top.total())
flat[50].v = 10 ** 30
OUT.append(top.total())
flat[50].v = None
try:
    top.total()
except TypeError as e:
    names = names_of(e)
    OUT.append(('total TypeError', [n for n, _ in names[1:]] == ['total'] * (len(names) - 1), len(names) > 1))
flat[50].v = 5
OUT.append(top.total())

# a child of another class in the middle of a list, and a tuple of mixed things
class Odd:
    def __init__(self):
        self.v = 1000
    def total(self):
        return self.v
    def size(self):
        return 100
    def both(self):
        return 5

holders = [n for n in flat if len(n.kids) == 3]
holder = holders[5]
holder.kids.insert(1, Odd())
OUT.append((top.size(), top.total()))
del holder.kids[1]
holder.pair = (Odd(), holder.kids[0], Odd())
OUT.append(top.both())
holder.pair = (holder.kids[0], holder.kids[-1])
OUT.append((top.size(), top.total(), top.both()))


# ---- 5. an exception through activations of several functions
class Chain:
    def __init__(self, n):
        self.n = n
        self.log = 0

    def a(self, k):
        self.log += 1
        if k == 0:
            return self.n // (self.n - self.n)
        return self.b(k - 1) + 1

    def b(self, k):
        self.log += 2
        return self.c(k) + 2

    def c(self, k):
        return self.a(k) + 3

ch = Chain(7)
def run_chain(k):
    try:
        return ch.a(k)
    except ZeroDivisionError as e:
        return names_of(e)
for _ in range(50):
    got = run_chain(6)
OUT.append(got[-6:])
OUT.append(ch.log)


# ---- 6. functions called from C: sort keys, comparisons, hashes
class Card:
    def __init__(self, rank, suit):
        self.rank = rank
        self.suit = suit

    def key(self):
        return self.rank * 4 + self.suit

    def __lt__(self, other):
        return self.key() < other.key()

    def __eq__(self, other):
        return self.key() == other.key()

    def __hash__(self):
        return self.key() * 31

def card_key(c):
    return (c.suit * 13 + c.rank) % 17

cards = [Card((i * 7) % 13, (i * 5) % 4) for i in range(52)]
for _ in range(40):
    a = sorted(cards)
    b = sorted(cards, key=card_key)
    c = [x.key() for x in a[:5]]
OUT.append((c, [x.key() for x in b[:5]]))
seen = {}
for _ in range(30):
    for x in cards:
        seen[x] = seen.get(x, 0) + 1
OUT.append((len(seen), sum(seen.values())))
OUT.append(sum(list(map(card_key, cards))))
def bad_key(c):
    return c.rank // (c.suit - c.suit)
try:
    sorted(cards, key=bad_key)
except ZeroDivisionError as e:
    OUT.append(('bad_key', names_of(e)[-1]))


# ---- 7. a call site that sees three classes
class Sq:
    def __init__(self, s): self.s = s
    def area(self): return self.s * self.s
class Rc:
    def __init__(self, w, h):
        self.w = w
        self.h = h
    def area(self): return self.w * self.h
class Tr:
    def __init__(self, b, h):
        self.b = b
        self.h = h
    def area(self): return self.b * self.h // 2

shapes = []
for i in range(40):
    shapes.append(Sq(i % 7 + 1))
    shapes.append(Rc(i % 5 + 1, i % 3 + 1))
    shapes.append(Tr(i % 4 + 2, i % 6 + 2))
def areas():
    t = 0
    for _ in range(300):
        for s in shapes:
            t += s.area()
    return t
OUT.append(areas())
shapes[7].w = 1.5
OUT.append(areas())
shapes[7].w = 2


# ---- 8. a branch that had never run when the function was compiled
class Meter:
    def __init__(self):
        self.count = 0
        self.errors = 0
        self.last = None

    def feed(self, x):
        self.count += 1
        if x < 0:
            self.errors += 1
            self.last = 'negative %d' % x
            return self.recover(x)
        return self.scale(x)

    def scale(self, x):
        self.last = x
        return x * 2 + self.count % 3

    def recover(self, x):
        if x < -5000:
            raise ValueError(self.last)
        return -x

m = Meter()
t = 0
for i in range(3000):
    t += m.feed(i)
OUT.append((t, m.count, m.errors))
for i in range(3000):
    t += m.feed(i if i % 9 else -i)
OUT.append((t, m.count, m.errors, m.last))
try:
    for i in range(300):
        t += m.feed(-i * 50)
except ValueError as e:
    OUT.append((str(e), m.count, [n for n, _ in names_of(e)][-2:]))


# ---- 9. things a frameless body cannot do itself: it leaves, the interpreter does them
class Base:
    def describe(self, n):
        return 'base%d' % n

class Derived(Base):
    def __init__(self):
        self.calls = 0

    def describe(self, n):
        self.calls += 1
        return super().describe(n) + '!'

    def names(self, n):
        local_value = n * 2
        self.calls += 1
        return sorted(locals().keys()), local_value

    def spread(self, n):
        self.calls += 1
        return self.gather(n, *[n + 1, n + 2], extra=n + 3)

    def gather(self, a, b, c, extra=0):
        return a + b + c + extra

d = Derived()
r = None
for i in range(400):
    r = (d.describe(i), d.names(i), d.spread(i))
OUT.append((r, d.calls))

def gen_user(n):
    t = 0
    for v in squares(n):
        t += half(v)
    return t

def squares(n):
    for i in range(n):
        yield i * i

def half(v):
    if v > 10 ** 6:
        return 0
    return v // 2

for _ in range(200):
    r = gen_user(60)
OUT.append(r)


# ---- 10. collections while frameless activations with iterators are suspended
import gc

class Maker:
    def __init__(self, v):
        self.v = v
        self.kids = []
        self.made = None

    def build(self, depth):
        self.made = [self.v, depth, [depth] * 3]
        if depth == 3:
            gc.collect()
        t = len(self.made[2])
        for k in self.kids:
            t += k.build(depth + 1)
        return t

mroot = Maker(0)
work = [(mroot, 0)]
while work:
    node, depth = work.pop()
    if depth < 5:
        for i in range(2):
            k = Maker(depth * 2 + i)
            node.kids.append(k)
            work.append((k, depth + 1))
r = 0
for _ in range(12):
    r = mroot.build(0)
OUT.append(r)

EXPECTED = [25877,
 1696,
 856,
 'classify: TypeError',
 25877,
 (4031280, 81880, 0, 10, 40),
 639377.0,
 869586,
 ('TypeError', True, [('ev', 65), ('mul', 79), ('ev', 65), ('mul', 79), ('ev', 65), ('mul', 79)], 10),
 650604,
 531658,
 (531658, 511),
 (531658, 511, 0),
 117555,
 -6852,
 11448,
 'RecursionError',
 451,
 [1093, 18480, 2595, 61, 7, 923],
 147800,
 (4, 3),
 (5, 4),
 18468.5,
 1000000000000000000000000018468,
 ('total TypeError', True, True),
 18473,
 (1193, 19473),
 2593,
 (1093, 18473, 2595),
 [('b', 357), ('c', 360), ('a', 353), ('b', 357), ('c', 360), ('a', 352)],
 950,
 ([0, 1, 2, 3, 4], [0, 51, 17, 34, 38]),
 (52, 1560),
 408,
 ('bad_key', ('bad_key', 408)),
 388800,
 387450.0,
 (9000000, 3000, 0),
 (17499168, 6000, 333, 2999),
 ('negative -5050', 6102, ['feed', 'recover']),
 (('base399!', (['local_value', 'n', 'self'], 798), 1602), 1200),
 35090,
 189]

for i in range(len(EXPECTED)):
    assert OUT[i] == EXPECTED[i], (i, OUT[i], EXPECTED[i])
assert len(OUT) == len(EXPECTED), (len(OUT), len(EXPECTED))
print('fast calls ok')
