# Attribute reads in native regions: numeric fields typed for their use,
# other values (lists, objects) copied into the register, and the object's
# class and shape checked once per entry when the region never writes its
# register. Whatever changes the object (a hole that stores an attribute,
# adds one, changes the class or replaces it) must still be seen.

class Acc:
    def __init__(self):
        self.step = 3
        self.limit = 1 << 40
        self.data = [1, 2, 3, 4] * 16
        self.scale = 0.5

    def run(self, n):
        total = 0
        for i in range(n):
            if total < self.limit:
                total += self.step + self.data[i & 63]
        return total

    def floats(self, n):
        total = 0.0
        for i in range(n):
            total += self.scale * self.data[i & 3]
        return total


def poke(acc, i):
    if i == 50:
        acc.step = 10        # same type: read again after the hole
    if i == 60:
        acc.extra = 1        # a new attribute: another shape
    if i == 70:
        acc.data = tuple([5, 6, 7, 8] * 16)
    if i == 80:
        acc.step = 2.5       # another type


def with_holes(acc, n):
    total = 0
    for i in range(n):
        poke(acc, i)
        total += acc.step + acc.data[i & 63]
    return total


class Other:
    def __init__(self):
        self.step = 100
        self.limit = 1 << 40
        self.data = [7] * 64
        self.scale = 2.0


def swap_class(acc, n):
    total = 0
    for i in range(n):
        if i == 40:
            acc.__class__ = Other   # a class change: the type check catches it
        total += acc.step + acc.data[i & 63]
    return total


def many(objs):
    total = 0
    for o in objs:
        total += o.step * 2 + o.data[0]
    return total


shared = Acc()


def global_reads(n):
    total = 0
    for i in range(n):
        total += shared.step + shared.data[i & 7]
    return total


def rebound_self(acc, n):
    total = 0
    for i in range(n):
        if i == 30:
            exec('acc = Other()')   # no effect: exec cannot rebind the caller's locals
        total += acc.step
    return total


class Pair:
    def __init__(self, a, b):
        self.a = a
        self.b = b


def nested_objects(p, n):
    total = 0
    for i in range(n):
        total += p.a.step + p.b.data[i & 3]
    return total


def exec_rebinds():
    x = 0
    exec('x = 1')
    return x == 1


for _ in range(10):
    assert Acc().run(1000) == 5500
    assert Acc().floats(1000) == 1250.0
    assert with_holes(Acc(), 100) == 870.0
    assert swap_class(Acc(), 100) == 550
    objs = [Acc() for _ in range(5)] + [Other() for _ in range(5)]
    objs[2].step = 4
    assert many(objs) == 1072
    assert global_reads(800) == 4400
    assert rebound_self(Acc(), 60) == (30 * 3 + 30 * 100 if exec_rebinds() else 60 * 3)
    assert nested_objects(Pair(Acc(), Other()), 40) == 400
