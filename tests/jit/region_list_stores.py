# list[int] = value inside native regions (ITEM_ADDR + ITEM_STORE): numbers
# written in place, other values copied, a heap reference into an old list
# leaving for the interpreter's write barrier. Every case must behave like
# the interpreter: negative and out-of-range indexes, containers that are
# not lists, values of any type, lists growing in a hole.

import gc


def bump(xs, n):
    for i in range(n):
        j = i % len(xs)
        xs[j] = xs[j] + 1
    return xs


def fill(flags, start, n, step):
    for j in range(start, n, step):
        flags[j] = False
    return flags


def negative(xs, n):
    for i in range(n):
        xs[-1 - (i % len(xs))] = i
    return xs


def floats(xs, n):
    for i in range(n):
        xs[i % len(xs)] = i * 0.5
    return xs


def copy_values(dst, src, n):
    for i in range(n):
        dst[i] = src[i]
    return dst


class Box:
    def __init__(self, v):
        self.v = v


def objects(dst, n):
    for i in range(n):
        dst[i % len(dst)] = Box(i)
    return [b.v for b in dst]


def out_of_range(xs, n):
    for i in range(n):
        xs[i] = i
    return xs


def growing(xs, n):
    for i in range(n):
        xs.append(0)
        xs[i] = xs[i] + i
    return xs


shared = [0] * 16


def global_store(n):
    for i in range(n):
        shared[i & 15] = shared[i & 15] + 2
    return shared


class Holder:
    def __init__(self):
        self.data = [0] * 8


def attr_store(h, n):
    for i in range(n):
        h.data[i & 7] = h.data[i & 7] + i
    return h.data


def maybe_dict(c, n):
    for i in range(n):
        c[i % 4] = c[i % 4] + 1
    return c


for _ in range(5):
    assert bump([0] * 10, 1000) == [100] * 10
    f = fill([True] * 100, 4, 100, 3)
    assert f.count(False) == len(list(range(4, 100, 3))) and f[4] is False and f[5] is True
    assert negative([0] * 5, 12) == [9, 8, 7, 11, 10]
    assert floats([0] * 4, 10) == [4.0, 4.5, 3.0, 3.5]
    src = ['a', None, (1, 2), 3.5, True, [7], 5] * 3
    assert copy_values([0] * 21, src, 21) == src
    assert objects([None] * 3, 30) == [27, 28, 29]
    try:
        out_of_range([0] * 5, 6)
        raise AssertionError('IndexError expected')
    except IndexError:
        pass
    g = growing([], 10)
    assert g[:10] == list(range(10)) and len(g) == 10
    for k in range(16):
        shared[k] = 0
    assert global_store(160) == [20] * 16
    assert attr_store(Holder(), 16) == [i + i + 8 for i in range(8)]
    assert maybe_dict([0] * 4, 8) == [2] * 4
    assert maybe_dict({0: 0, 1: 0, 2: 0, 3: 0}, 8) == {0: 2, 1: 2, 2: 2, 3: 2}

# An old list (survived collections) storing young objects: the barrier.
old = [None] * 64
gc.collect()
gc.collect()
for _ in range(3):
    objects(old, 640)
    gc.collect()
    assert [b.v for b in old] == list(range(576, 640))
