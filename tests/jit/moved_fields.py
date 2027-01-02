"""Instances whose fields moved out of them, in compiled code.

An instance keeps its fields in itself until it is given more attributes than
it has room for; then they move to a block (tests/415_moved_fields.py). The
code compiled for a class whose instances never moved takes an instance for
its own storage, and must turn away the first one that moved; code compiled
afterwards handles both. Here: loops over instances that all moved, over both
kinds with one shape, a class whose first moved instance comes after its code
was compiled, methods inlined and called, properties, stores, new attributes,
constructions, and the collector moving all of it around. Every loop is
checked against the same steps over plain lists.
"""
import gc

STRESS = gc.stats()['threshold'] < 20000
ALIVE = []                                     # no block is given back while blocks are counted
ROUNDS = 12 if STRESS else 120
EXTRA = ['e%d' % i for i in range(40)]


def widen(obj, count):
    for i in range(count):
        setattr(obj, EXTRA[i], i)
    return obj


class Body:
    def __init__(self, x, y, vx, vy, mass):
        self.x = x
        self.y = y
        self.vx = vx
        self.vy = vy
        self.mass = mass

    def energy(self):
        return 0.5 * self.mass * (self.vx * self.vx + self.vy * self.vy)

    def push(self, dvx, dvy):
        self.vx = self.vx + dvx
        self.vy = self.vy + dvy
        return self.vx

    @property
    def speed2(self):
        return self.vx * self.vx + self.vy * self.vy


def advance(bodies, n, dt):
    for i in range(n):
        bi = bodies[i]
        for j in range(i + 1, n):
            bj = bodies[j]
            dx = bi.x - bj.x
            dy = bi.y - bj.y
            d2 = dx * dx + dy * dy + 0.01
            mag = dt / (d2 * d2 ** 0.5)
            bm = bj.mass * mag
            bi.vx = bi.vx - dx * bm
            bi.vy = bi.vy - dy * bm
            bm = bi.mass * mag
            bj.vx = bj.vx + dx * bm
            bj.vy = bj.vy + dy * bm
    for b in bodies:
        b.x = b.x + dt * b.vx
        b.y = b.y + dt * b.vy


def advance_plain(state, n, dt):
    for i in range(n):
        bi = state[i]
        for j in range(i + 1, n):
            bj = state[j]
            dx = bi[0] - bj[0]
            dy = bi[1] - bj[1]
            d2 = dx * dx + dy * dy + 0.01
            mag = dt / (d2 * d2 ** 0.5)
            bm = bj[4] * mag
            bi[2] = bi[2] - dx * bm
            bi[3] = bi[3] - dy * bm
            bm = bi[4] * mag
            bj[2] = bj[2] + dx * bm
            bj[3] = bj[3] + dy * bm
    for b in state:
        b[0] = b[0] + dt * b[2]
        b[1] = b[1] + dt * b[3]


def energies(bodies):
    total = 0.0
    for b in bodies:
        total += b.energy() + b.speed2
    return total


def energies_plain(state):
    total = 0.0
    for b in state:
        total += 0.5 * b[4] * (b[2] * b[2] + b[3] * b[3]) + (b[2] * b[2] + b[3] * b[3])
    return total


def pushes(bodies, d):
    total = 0.0
    for b in bodies:
        total += b.push(d, -d)
    return total


def pushes_plain(state, d):
    total = 0.0
    for b in state:
        b[2] = b[2] + d
        b[3] = b[3] - d
        total += b[2]
    return total


def start(n):
    return [[float(i), float(i * i % 7), 0.5 * i, -0.25 * i, 1.0 + i] for i in range(n)]


def same(bodies, state):
    for b, s in zip(bodies, state):
        assert [b.x, b.y, b.vx, b.vy, b.mass] == s, ([b.x, b.y, b.vx, b.vy, b.mass], s)


def run(bodies, state, rounds=ROUNDS):
    n = len(bodies)
    for r in range(rounds):
        advance(bodies, n, 0.01)
        advance_plain(state, n, 0.01)
        assert energies(bodies) == energies_plain(state)
        assert pushes(bodies, 0.125) == pushes_plain(state, 0.125)
    same(bodies, state)


# --- every instance moved (more attributes than an instance ever holds) --------

class Wide(Body):
    pass


state = start(9)
bodies = [widen(Wide(*s), 34) for s in state]
ALIVE.append(bodies)
blocks = gc.stats()['shape_blocks']
run(bodies, state)
assert gc.stats()['shape_blocks'] == blocks
for b in bodies:
    assert b.e0 == 0 and b.e33 == 33

# --- both kinds with one shape, in one loop -----------------------------------

class Both(Body):
    pass


state = start(12)
early = [Both(*s) for s in state[:6]]
ALIVE.append(early)
before = gc.stats()['shape_blocks']
for b in early: b.tag = 'early'                # no room: these six move
assert gc.stats()['shape_blocks'] == before + 6
late = [Both(*s) for s in state[6:]]           # the class knows now: these have the room
for b in late: b.tag = 'late'
assert gc.stats()['shape_blocks'] == before + 6
bodies = [b for pair in zip(early, late) for b in pair]
state = [s for pair in zip(state[:6], state[6:]) for s in pair]
run(bodies, state)
assert [b.tag for b in bodies] == ['early', 'late'] * 6

# --- the first instance that moves comes after the code was compiled -----------

class Then(Body):
    pass


state = start(16)
bodies = [Then(*s) for s in state]
ALIVE.append(bodies)
before = gc.stats()['shape_blocks']
run(bodies, state)                             # compiled for instances that are their own storage
assert gc.stats()['shape_blocks'] == before
for b in bodies[::2]: b.tag = 1                # half of them move now, with a shape the code never saw
assert gc.stats()['shape_blocks'] == before + 8
run(bodies, state)
for b in bodies[1::2]: b.tag = 2               # and the rest
run(bodies, state)
fresh = start(6)
bodies += [Then(*s) for s in fresh]            # new ones have the room: one shape, both kinds
for b in bodies[16:]: b.tag = 3
state += fresh
run(bodies, state)

# A shape the compiled code knows from instances with room, met in one that moved.
class Known:
    def __init__(self, a, b):
        self.a = a
        self.b = b


def known_sum(objs):
    total = 0
    for o in objs:
        total += o.a * 3 + o.b + o.c
        o.c = o.c + 1
    return total


objs = [Known(i, i + 1) for i in range(20)]    # the first eight have room to spare
for o in objs[:8]: o.c = 5
expected = sum(i * 3 + i + 1 + 5 for i in range(8))
for r in range(ROUNDS * 4):
    assert known_sum(objs[:8]) == expected + 8 * r
before = gc.stats()['shape_blocks']
for o in objs[8:]: o.c = 5                     # the same shape, out of the object
assert gc.stats()['shape_blocks'] == before + 12
base = known_sum(objs[:8])
for r in range(ROUNDS * 4):
    assert known_sum(objs[8:]) == sum(i * 3 + i + 1 + 5 for i in range(8, 20)) + 12 * r
assert known_sum(objs[:8]) == base + 8

# --- a new attribute from compiled code, on instances of both kinds ------------

class Grows:
    def __init__(self, v):
        self.v = v


def label(objs, k):
    for o in objs:
        o.label = o.v + k
    t = 0
    for o in objs:
        t += o.label
    return t


for r in range(ROUNDS):
    objs = [Grows(i) for i in range(30)]
    for o in objs[::3]:                        # some are full when the store comes
        widen(o, 3 + r % 4)
    assert label(objs, r) == sum(range(30)) + 30 * r
    for o in objs[::3]:
        assert o.e0 == 0 and o.label == o.v + r

# --- built in compiled code: a class whose instances have moved ---------------

class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def dot(self, other):
        return self.x * other.x + self.y * other.y


def build_points(n, k):
    total = 0
    last = None
    for i in range(n):
        p = Point(i, k)
        q = Point(k, i + 1)
        total += p.dot(q)
        last = p
    return total, last


for r in range(ROUNDS):
    total, last = build_points(200, r)
    assert total == sum(i * r + r * (i + 1) for i in range(200)), r
    if r == ROUNDS // 2:
        widen(last, 8)                         # one of them moves: the class is marked
        assert last.x == 199 and last.e7 == 7
    assert (last.x, last.y) == (199, r)

# --- a function called from compiled code that writes references at once -------
# (A fast body keeps its writes pending until it returns, unless a read may be
# of what one of them wrote: from there each store is done where it stands.)

class Link:
    def __init__(self, i):
        self.i = i
        self.last = None
        self.other = None
        self.count = 0


def relink(a, b, item):
    a.count = a.count + 1                      # a write, kept pending
    seen = b.count                             # a read that write may be of (a may be b)
    b.last = item                              # a reference, stored at once
    a.other = item                             # and another
    return seen


def relink_all(links, items, n):
    t = 0
    k = len(links)
    for r in range(n):
        for i in range(k):
            t += relink(links[i], links[(i + r) % k], items[r & 3])
    return t


def relink_plain(state, items, n):
    t = 0
    k = len(state)
    for r in range(n):
        for i in range(k):
            a, b = state[i], state[(i + r) % k]
            a[0] = a[0] + 1
            t += b[0]
            b[1] = items[r & 3]
            a[2] = items[r & 3]
    return t


items = [['a'], ['b'], ['c'], ['d']]
for widened in (0, 34):                        # in themselves, then every one of them moved
    links = [widen(Link(i), widened) for i in range(12)]
    state = [[0, None, None] for i in range(12)]
    for r in range(ROUNDS // 3):
        assert relink_all(links, items, 201 + r) == relink_plain(state, items, 201 + r)
        for link, s in zip(links, state):
            assert [link.count, link.last, link.other] == s, (widened, r)
    assert all(link.i == i for i, link in enumerate(links))

# --- old instances that moved, written from compiled code ----------------------

class Holder:
    def __init__(self, i):
        self.i = i
        self.item = None


def refill(holders, k):
    for h in holders:
        h.item = [h.i, k]                      # a young list into an old instance
    return len(holders)


holders = [widen(Holder(i), 34) for i in range(40 if STRESS else 300)]
gc.collect()
for r in range(ROUNDS):
    refill(holders, r)
    if r % 10 == 0:
        junk = [[j] for j in range(3000 // (10 if STRESS else 1))]
        junk = None
    for h in holders[::17]:
        assert h.item == [h.i, r] and h.e5 == 5
gc.collect()
for h in holders:
    assert h.item == [h.i, ROUNDS - 1] and h.e0 == 0

# --- and none of it leaves the compiled code for good ---------------------------
# What a child process says of its own compiled code (TINYPY_JIT_STATS): a loop
# over instances that moved is not given up, and code compiled before a class
# had any such instance is compiled again when it has.
try:
    import os
except ImportError:
    os = None
import sys


def run_child(source):
    """(exit code, what it printed, its TINYPY_JIT_STATS line as a dict or None)."""
    child, out, err = 'moved_fields_child.py', 'moved_fields_child.out', 'moved_fields_child.err'
    with open(child, 'w') as f:
        f.write(source)
    if sys.platform == 'win32':
        cmd = '"set TINYPY_JIT_STATS=1&& "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err + '"'
    else:
        cmd = 'TINYPY_JIT_STATS=1 "' + sys.executable + '" ' + child + ' > ' + out + ' 2> ' + err
    code = os.system(cmd)
    with open(out, 'r') as f:
        printed = f.read()
    with open(err, 'r') as f:
        report = f.read()
    for path in (child, out, err):
        os.remove(path)
    stats = None
    if '] compiled=' in report:     # a build without the JIT prints nothing
        stats = {}
        for word in ('compiled=' + report.split('] compiled=')[1].split('\n')[0]).split():
            key, value = word.split('=')
            stats[key] = int(value)
        # attribute and method sites that went to their helper: a cache that missed
        stats['attribute_helpers'] = 0
        for line in report.split('\n'):
            if '] helper calls ' in line and line.split()[-2] in (
                    'LOAD_ATTR', 'LOAD_ATTR_IC', 'STORE_ATTR', 'STORE_ATTR_IC', 'LOAD_METHOD', 'LOAD_METHOD_IC'):
                stats['attribute_helpers'] += int(line.split()[-1])
    return code, printed, stats, report


# A run that makes every loop leave every few trips (TINYPY_JIT_FUEL, which
# this process cannot see) says nothing about entries: this loop tells.
PROBE = """
def count(n):
    t = 0
    for i in range(n):
        t += i & 3
    return t
print(count(200000))
"""

CLASS = """
class Node:
    def __init__(self, v):
        self.v = v
        self.w = v + 1

    def both(self):
        return self.v + self.w

def work(nodes):
    t = 0
    for node in nodes:
        t += node.v + node.w + node.z
        t += node.both()
        node.z = node.z + 1
    return t
"""

# Every instance has moved when the loop gets hot (36 attributes).
ALL_MOVED = CLASS + """
def main():
    nodes = [Node(i) for i in range(300)]
    names = ['e' + str(k) for k in range(33)]
    for node in nodes:
        node.z = 1
        for name in names: setattr(node, name, 0)
    t = 0
    for r in range(600):
        t += work(nodes)
    return t
print(main())
"""

# The loop is compiled for instances that are their own storage; then the
# same shape comes in instances that moved, and in new ones that did not.
LATE = CLASS + """
def main():
    nodes = [Node(i) for i in range(300)]
    first = [nodes[i] for i in range(8)]       # these have room to spare
    for node in first: node.z = 1
    t = 0
    for r in range(3000):
        t += work(first)
    for i in range(8, 300): nodes[i].z = 1     # no room: they move
    more = [Node(i) for i in range(300)]
    for node in more: node.z = 1               # the class knows now: room
    both = nodes + more
    for r in range(600):
        t += work(both)
    return t
print(main())
"""


# Sites that are not in a loop of their own: each one compiled around its
# cache, which holds a class whose instances have all moved. A forwarding
# descriptor (read and written in line) and methods among them.
CACHES = """
class Field:
    def __init__(self, name):
        self.name = name
    def __get__(self, obj, owner):
        if obj is None: return self
        return obj._x
    def __set__(self, obj, value):
        obj._x = value

class Node:
    x = Field('x')
    def __init__(self, v):
        self.v = v
        self.w = v + 1
        self._x = v
    def both(self):
        return self.v + self.w
    def put(self, k):
        self.w = k
        return k

def touch(o, k):
    t = o.v + o.w
    o.w = t & 7
    t += o.both()
    t += o.put(k & 3)
    t += o.x
    o.x = t & 15
    return t + o.z

def main():
    nodes = [Node(i) for i in range(64)]
    names = ['e' + str(k) for k in range(34)]
    for node in nodes:
        node.z = 1
        for name in names: setattr(node, name, 0)
    t = 0
    for r in range(2000):
        for node in nodes:
            t += touch(node, r)
    return t
print(main())
"""


# A class one of whose instances was not made with a shape (a native type's
# __new__ given the class): compiled code no longer takes the type's word
# that an instance has one, and looks at each. Every other one has moved.
UNSHAPED = CLASS + """
def main():
    try:
        odd = list.__new__(Node)
    except TypeError:
        odd = None
    nodes = [Node(i) for i in range(300)]
    names = ['e' + str(k) for k in range(33)]
    for node in nodes:
        node.z = 1
        for name in names: setattr(node, name, 0)
    t = 0
    for r in range(600):
        t += work(nodes)
    return t
print(main())
"""


def expected_all_moved():
    return sum(sum(2 * (2 * i + 1) + 1 + r for i in range(300)) for r in range(600))


def expected_late():
    t = sum(sum(2 * (2 * i + 1) + 1 + r for i in range(8)) for r in range(3000))
    for r in range(600):
        t += sum(2 * (2 * i + 1) + 3001 + r for i in range(8))
        t += sum(2 * (2 * i + 1) + 1 + r for i in range(8, 300))
        t += sum(2 * (2 * i + 1) + 1 + r for i in range(300))
    return t


def expected_caches():
    total = 0
    for i in range(64):
        v, w, x = i, i + 1, i
        for r in range(2000):
            t = v + w
            w = t & 7
            t += v + w
            w = r & 3
            t += r & 3
            t += x
            x = t & 15
            total += t + 1
    return total


if os is not None and sys.executable != '' and not STRESS:
    code, printed, stats, report = run_child(PROBE)
    assert code == 0 and printed.strip() == str(sum(i & 3 for i in range(200000))), (printed, report)
    telling = stats is not None and stats['compiled'] != 0 and stats['resumes'] < 16

    code, printed, stats, report = run_child(ALL_MOVED)
    assert code == 0 and printed.strip() == str(expected_all_moved()), (printed, report)
    if telling:                                # (its setup leaves once per instance)
        assert stats['disabled_entries'] == 0 and stats['resumes'] < 400, report

    code, printed, stats, report = run_child(UNSHAPED)
    assert code == 0 and printed.strip() == str(expected_all_moved()), (printed, report)
    if telling:
        assert stats['disabled_entries'] == 0 and stats['resumes'] < 400, report

    code, printed, stats, report = run_child(LATE)
    assert code == 0 and printed.strip() == str(expected_late()), (printed, report)
    if telling:
        assert stats['disabled_entries'] == 0 and stats['resumes'] < 64, report
        assert stats['version_recompiled'] >= 1, report

    code, printed, stats, report = run_child(CACHES)
    assert code == 0 and printed.strip() == str(expected_caches()), (printed, report)
    if telling:                                # 128,000 calls, seven such sites in each
        assert stats['attribute_helpers'] < 2000, report

print('ok')
