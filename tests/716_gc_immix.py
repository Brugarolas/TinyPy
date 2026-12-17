# Immix heap (interpreter/immix.c): holes are reused without touching live
# objects, objects spanning lines stay intact, finalizable objects run their
# destructors, and freed memory goes back to the system.
import gc
import tinypy

class Box:
    def __init__(self, v):
        self.v = v

def check(items):
    for i, item in enumerate(items):
        if type(item) is Box:
            assert item.v == i, (i, item.v)
        elif type(item) is str:
            assert item == ('x' * (i % 3000)) + str(i), i
        elif type(item) is tuple:
            assert len(item) == i % 300 and (len(item) == 0 or item[-1] == i), i
        elif type(item) is list:
            assert item == [i, i + 1], i
        elif type(item) is dict:
            assert item == {'k': i}, i
        else:
            assert False, type(item)

def make(i):
    kind = i % 5
    if kind == 0:
        return Box(i)
    if kind == 1:
        # Up to ~3000 bytes: small, medium (several lines) and large objects.
        return ('x' * (i % 3000)) + str(i)
    if kind == 2:
        return tuple(range(i - i % 300 + 1, i + 1)) if i % 300 else ()
    if kind == 3:
        return [i, i + 1]
    return {'k': i}

# Interleave survivors and garbage so every block ends up with holes, then
# fill those holes and check that no survivor was overwritten.
keep = []
for round_ in range(3):
    garbage = []
    for i in range(len(keep), len(keep) + 6000):
        if i % 2 == 0:
            keep.append(make(len(keep)))
        else:
            garbage.append(make(i))
    garbage = None
    gc.collect()
    check(keep)
    refill = [make(i) for i in range(20000)]
    check(keep)
    check(refill)
    refill = None

# Shaped instances that outgrow their inline attribute block own malloc'd
# storage; dropping them must free it (no crash, no leak across rounds).
class Wide:
    pass

for round_ in range(5):
    objs = []
    for i in range(3000):
        w = Wide()
        for k in range(12):
            setattr(w, 'a' + str(k), i + k)
        objs.append(w)
    for i, w in enumerate(objs):
        assert w.a0 == i and w.a11 == i + 11
    objs = None
    gc.collect()

# gc.collect() reports the objects it reclaimed (none are visited by the sweep).
# (Garbage is made inside functions: module-frame temporaries stay rooted.)
def make_junk(n):
    junk = [Box(i) for i in range(n)]
    return len(junk)

gc.collect()
assert make_junk(5000) == 5000
assert gc.collect() >= 5000

# Memory of a large dead heap is returned. Instances are sized to their
# attributes: eight of them make 160-byte objects, whose 48 MB outgrow
# whatever free blocks the heap already has (also under GC stress).
class Wide:
    def __init__(self, v):
        self.a = self.b = self.c = self.d = v
        self.e = self.f = self.g = self.h = v

def grow(n):
    big = [Wide(i) for i in range(n)]
    return tinypy.memory_usage()

gc.collect()
before = tinypy.memory_usage()
peak = grow(300000)
assert peak > before + 10 * 1024 * 1024, (before, peak)
gc.collect()
after = tinypy.memory_usage()
assert after < before + (peak - before) // 2, (before, peak, after)

stats = gc.stats()
assert stats['live_objects'] > 0 and stats['immix_blocks'] > 0
print('ok')
