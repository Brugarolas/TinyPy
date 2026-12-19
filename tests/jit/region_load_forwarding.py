# Repeated field reads and item addresses in a region share one load
# (jit_opt_load_forwarding) only while nothing between them may change what
# they read: an attribute store, a list replaced or grown, a register
# rebound. Item stores and negative indices keep working.


class C:
    def __init__(self):
        self.a = 1
        self.xs = [0] * 10


# The attribute changes between two reads of it.
def reread_after_store(o, n):
    t = 0
    i = 0
    while i < n:
        t += o.a
        o.a = o.a + 1
        t += o.a
        i += 1
    return t


# The list a field holds is replaced in the middle of the loop.
def list_replaced(o, n):
    t = 0
    i = 0
    while i < n:
        t += o.xs[3]
        if i == 50:
            o.xs = [7] * 10
        t += o.xs[3]
        i += 1
    return t


# The list grows (its items may move) between two reads of one item.
def grown(xs, n):
    t = 0
    i = 0
    while i < n:
        t += xs[0]
        xs.append(i)
        t += xs[0]
        xs[0] = i
        i += 1
    return t


# Item stores between reads of the same and of other items.
def stores_between(xs, n):
    t = 0
    i = 0
    while i < n:
        j = i % 8
        t += xs[j]
        xs[j] = xs[j] + 3
        t += xs[j] + xs[7 - j]
        i += 1
    return t


# Negative indices, and one out of range.
def negative(xs, n):
    t = 0
    i = 0
    while i < n:
        t += xs[-1 - i % 5]
        xs[-1] = xs[-1] + 1
        i += 1
    return t


# The register holding the object is rebound between two reads.
def rebound(a, b, n):
    t = 0
    i = 0
    o = a
    while i < n:
        t += o.a
        if i % 3 == 0:
            o = b
        else:
            o = a
        t += o.a * 2
        i += 1
    return t


for rep in range(3):
    o = C()
    assert reread_after_store(o, 300) == 90600

    o = C()
    o.xs[3] = 2
    assert list_replaced(o, 200) == 2295

    xs = [5]
    assert grown(xs, 200) == 39412
    assert len(xs) == 201 and xs[0] == 199

    xs = list(range(8))
    assert stores_between(xs, 400) == 94200

    xs = [1, 2, 3, 4, 5, 6]
    assert negative(xs, 300) == 10050
    assert xs[-1] == 306

    a = C()
    b = C()
    b.a = 10
    assert rebound(a, b, 300) == 3600

try:
    negative([1, 2, 3], 10)
    assert False
except IndexError:
    pass
