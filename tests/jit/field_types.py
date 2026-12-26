"""A shape remembers the type of everything stored in each field, and compiled code reads a field that has only ever
held floats without checking: every way of storing another type must be noticed before the next read."""
import copy


class Body:
    def __init__(self, x, v, m):
        self.x = x
        self.v = v
        self.m = m


def energy(bodies, n):
    e = 0.0
    for i in range(n):
        b = bodies[i]
        e = e + b.m * b.v * b.v + b.x
    return e


def push(bodies, n, dt):
    for i in range(n):
        b = bodies[i]
        b.v = b.v + dt * b.m
        b.x = b.x + dt * b.v


def run(bodies, rounds):
    t = 0.0
    for r in range(rounds):
        push(bodies, len(bodies), 0.5)
        t = t + energy(bodies, len(bodies))
    return t


def fresh(k):
    return [Body(float(i), 0.25 * i, 1.0 + i) for i in range(k)]


def an_int_assigned():
    bodies = fresh(6)
    a = run(bodies, 2000)
    bodies[2].x = 7                 # an int where every Body.x was a float
    b = run(bodies, 2000)
    bodies[4].m = 3                 # and another field
    c = run(bodies, 2000)
    return a, b, c, type(bodies[2].x).__name__


def through_setattr():
    bodies = fresh(5)
    a = run(bodies, 2000)
    setattr(bodies[1], 'v', 2)
    b = run(bodies, 2000)
    return a, b


def deleted():
    bodies = fresh(5)
    a = run(bodies, 2000)
    del bodies[3].m
    try:
        run(bodies, 2000)
    except AttributeError as e:
        return a, str(e)
    return a, 'no error'


def a_string():
    bodies = fresh(4)
    a = run(bodies, 2000)
    bodies[0].x = 'far'
    try:
        run(bodies, 10)
    except TypeError:
        return a, 'TypeError'
    return a, 'no error'


def built_with_ints():
    bodies = fresh(4)
    a = run(bodies, 2000)
    bodies.append(Body(1, 2, 3))    # the constructor stores ints
    b = run(bodies, 2000)
    more = [Body(i, i, i) for i in range(300)]
    c = run(more[:6], 500)
    return a, b, c


def through_dict():
    bodies = fresh(4)
    a = run(bodies, 2000)
    bodies[1].__dict__['x'] = 5
    b = run(bodies, 2000)
    return a, b


def copied():
    bodies = fresh(4)
    a = run(bodies, 2000)
    twin = copy.copy(bodies[2])
    twin.v = 4                      # the copy has the class's shape: its fields are the same fields
    bodies.append(twin)
    b = run(bodies, 2000)
    return a, b


class Link:
    def __init__(self, value, nxt):
        self.value = value
        self.nxt = nxt


def chain_sum(head, n):
    s = 0
    for i in range(n):
        s += head.value
        head.value = head.value + 1
    return s


def link_values():
    a = Link(1, None)
    b = Link(2, a)
    s = 0
    for r in range(3000):
        s += chain_sum(b, 4) + chain_sum(a, 3)
    b.value = 2.5                   # ints so far
    t = 0.0
    for r in range(3000):
        t += chain_sum(b, 4)
    b.nxt = b                       # a Link where there was a Link; then something else
    a.nxt = 3
    return s, t, a.value, b.value, type(a.nxt).__name__


class Forward:
    def __get__(self, obj, owner):
        return obj._value

    def __set__(self, obj, value):
        obj._value = value


class Cell:
    value = Forward()

    def __init__(self, v):
        self._value = v


def fill(cell, values, n):
    for i in range(n):
        cell.value = values[i]      # the setter's own store, compiled into this site
    return cell.value


def cell_sum(cells, n):
    s = 0
    for i in range(n):
        c = cells[i]
        s = s + c._value            # read without a look while every _value is an int
    return s


def through_a_setter():
    cells = [Cell(k) for k in range(4)]
    # lists that end with a None store their items alike, whatever the items are: the site that reads them is the same
    # compiled code for all three
    ints = list(range(49)) + [None]
    a = 0
    for r in range(300):
        a += fill(cells[r % 4], ints, 49 - r % 3) + cell_sum(cells, 4)
    b = fill(cells[1], [0.5 * k for k in range(49)] + [None], 49)   # floats through the same compiled site
    c = cell_sum(cells, 4)
    fill(cells[2], ['w%d' % k for k in range(49)] + [None], 49)     # and strings
    try:
        d = cell_sum(cells, 4)
    except TypeError as e:
        d = type(e).__name__
    e = 0
    for r in range(300):
        e += fill(cells[3], ints, 49 - r % 5)
    return a, b, c, d, e, [type(x._value).__name__ for x in cells]


class Slot:
    def __init__(self, ref, n, w):
        self.ref = ref
        self.n = n
        self.w = w

    def put(self, v):
        self.ref = v

    def count(self, d):
        self.n = self.n + d


def relink(slots, targets, n):
    # a reference copied into a field (checked against the field's type while it has one), next to a field read
    # without a look
    s = 0
    for i in range(n):
        l = slots[i & 7]
        l.ref = targets[i & 7]
        s += l.n
    return s


def weigh(slots, n):
    t = 0.0
    for i in range(n):
        l = slots[i & 7]
        t += l.w * l.n
    return t


def through_methods(slots, values, n):
    for i in range(n):
        l = slots[i & 7]
        l.put(values[i & 7])        # a setter compiled into its call site
        l.count(1)
    return [l.n for l in slots]


def build_slots(refs, counts, n):
    out = [None] * 8
    for i in range(n):
        out[i & 7] = Slot(refs[i & 7], counts[i & 7], 0.5)
    return out


def types_after_compiling():
    # Every field starts with one type, the code is compiled, and then each field meets another one, a field at a
    # time: the compiled code must go on computing the same things (it is compiled again as the fields change).
    links = [Link(k, None) for k in range(8)]
    slots = [Slot(links[k], k, 0.5 * k) for k in range(8)]
    out = []
    for r in range(40):
        out.append(relink(slots, links, 500) + int(weigh(slots, 500)))
    mixed = list(links)
    mixed[3] = None
    mixed[5] = 7
    for r in range(40):
        out.append(relink(slots, mixed, 500) + int(weigh(slots, 500)))      # ref: a Link, None or an int
    slots[2].w = 3                                                         # w: an int among floats
    for r in range(40):
        out.append(relink(slots, mixed, 500) + int(weigh(slots, 500)))
    slots[6].n = 2.5                                                       # n: a float among ints
    for r in range(40):
        out.append(relink(slots, mixed, 500) + int(weigh(slots, 500)))
    a = sum(out), type(slots[3].ref).__name__, type(slots[5].ref).__name__, slots[6].n
    words = ['a', 'b', 'c', 'd', 'e', 'f', 'g', None]
    for r in range(40):
        b = through_methods(slots, links, 400)
    for r in range(40):
        b = through_methods(slots, words, 400)                             # strings through the compiled setter
    ints = [1, 2, 3, 4, 5, 6, 7, None]
    for r in range(40):
        made = build_slots(links, ints[:7] + [8], 400)                     # constructed in line: Links and ints
    for r in range(40):
        made = build_slots(words, [0.5] * 8, 400)                          # then strings, None and floats
    c = [(m.ref, m.n) for m in made]
    return a, b, [type(l.ref).__name__ for l in slots], c


EXPECTED = {
    'an_int_assigned': "(301409944625.0, 2105226954625.0, 4931724426125.0, 'float')",
    'through_setattr': '(155207601250.0, 1051625374875.0)',
    'deleted': '(155207601250.0, "\'Body\' object has no attribute \'m\'")',
    'a_string': "(70091546500.0, 'TypeError')",
    'built_with_ints': '(70091546500.0, 509327594250.0, 2458620937.5)',
    'through_dict': '(70091546500.0, 488273054500.0)',
    'copied': '(70091546500.0, 512368187250.0)',
    'link_values': "(112522500, 72024000.0, 9001, 12002.5, 'int')",
    'through_a_setter': "(70234, 24.0, 163.0, 'TypeError', 13800, ['int', 'float', 'str', 'int'])",
    'types_after_compiling': "((959680.0, 'NoneType', 'int', 2.5), [4000, 4001, 4002, 4003, 4004, 4005, 4002.5, 4007], ['str', 'str', 'str', 'str', 'str', 'str', 'str', 'NoneType'], [('a', 0.5), ('b', 0.5), ('c', 0.5), ('d', 0.5), ('e', 0.5), ('f', 0.5), ('g', 0.5), (None, 0.5)])",
}
RESULTS = {
    'an_int_assigned': an_int_assigned(),
    'through_setattr': through_setattr(),
    'deleted': deleted(),
    'a_string': a_string(),
    'built_with_ints': built_with_ints(),
    'through_dict': through_dict(),
    'copied': copied(),
    'link_values': link_values(),
    'through_a_setter': through_a_setter(),
    'types_after_compiling': types_after_compiling(),
}
for name in RESULTS:
    got = str(RESULTS[name])
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
