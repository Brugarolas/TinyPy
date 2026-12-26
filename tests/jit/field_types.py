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


EXPECTED = {
    'an_int_assigned': "(301409944625.0, 2105226954625.0, 4931724426125.0, 'float')",
    'through_setattr': '(155207601250.0, 1051625374875.0)',
    'deleted': '(155207601250.0, "\'Body\' object has no attribute \'m\'")',
    'a_string': "(70091546500.0, 'TypeError')",
    'built_with_ints': '(70091546500.0, 509327594250.0, 2458620937.5)',
    'through_dict': '(70091546500.0, 488273054500.0)',
    'copied': '(70091546500.0, 512368187250.0)',
    'link_values': "(112522500, 72024000.0, 9001, 12002.5, 'int')",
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
}
for name in RESULTS:
    got = str(RESULTS[name])
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
