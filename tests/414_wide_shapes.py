# Objects with more than 16 attributes: their shapes get a name table once
# they are looked up often, shared along a chain of shapes. Every lookup below
# is repeated enough to switch from the chain walk to the table.

class Wide:
    pass

NAMES = ['a%d' % i for i in range(64)]

def build(count, cls=Wide):
    obj = cls()
    for i in range(count):
        setattr(obj, NAMES[i], i)
    return obj

def check(obj, count):
    for _ in range(3):
        for i in range(64):
            name = NAMES[i]
            if i < count:
                assert hasattr(obj, name), (count, name)
                assert getattr(obj, name) == i
            else:
                assert not hasattr(obj, name), (count, name)
                assert getattr(obj, name, None) is None
        assert not hasattr(obj, 'missing')

# objects stopping at different points of one chain: the deepest shape's table
# serves the shorter ones, which must not see the attributes after their own
objs = {count: build(count) for count in (1, 8, 16, 17, 18, 24, 33, 48, 64)}
for _ in range(4):
    for count, obj in objs.items():
        check(obj, count)

# the short objects grow later, past shapes that already share a table
for count in (17, 24, 33):
    obj = objs[count]
    for i in range(count, 64):
        assert not hasattr(obj, NAMES[i])
        setattr(obj, NAMES[i], i)
        assert getattr(obj, NAMES[i]) == i
    check(obj, 64)

# branches: the same prefix, then different names
class Branch:
    pass

def branch(tag, extra):
    obj = build(20, Branch)
    for i in range(extra):
        setattr(obj, '%s%d' % (tag, i), (tag, i))
    return obj

left, right, stem = branch('l', 12), branch('r', 30), branch('x', 0)
for _ in range(20):
    for i in range(20):
        assert getattr(left, NAMES[i]) == i and getattr(right, NAMES[i]) == i and getattr(stem, NAMES[i]) == i
    for i in range(12):
        assert getattr(left, 'l%d' % i) == ('l', i)
        assert not hasattr(right, 'l%d' % i) and not hasattr(stem, 'l%d' % i)
    for i in range(30):
        assert getattr(right, 'r%d' % i) == ('r', i)
        assert not hasattr(left, 'r%d' % i) and not hasattr(stem, 'r%d' % i)
    assert not hasattr(stem, NAMES[20]) and not hasattr(left, NAMES[20])

# rebinding, deleting and re-adding keep their slots
obj = build(40)
for round in range(12):
    for i in range(40):
        setattr(obj, NAMES[i], (round, i))
    for i in range(40):
        assert getattr(obj, NAMES[i]) == (round, i)
del obj.a3
del obj.a39
for _ in range(10):
    assert not hasattr(obj, 'a3') and not hasattr(obj, 'a39')
    assert hasattr(obj, 'a4') and hasattr(obj, 'a38')
obj.a3 = 'back'
obj.a39 = 'again'
for _ in range(10):
    assert obj.a3 == 'back' and obj.a39 == 'again' and obj.a38 == (11, 38)
assert [n for n in NAMES if hasattr(obj, n)] == NAMES[:40]

# attribute syntax through inline caches and megamorphic sites
class Record:
    def __init__(self, seed):
        self.f0 = seed; self.f1 = seed + 1; self.f2 = seed + 2; self.f3 = seed + 3
        self.f4 = seed + 4; self.f5 = seed + 5; self.f6 = seed + 6; self.f7 = seed + 7
        self.f8 = seed + 8; self.f9 = seed + 9; self.f10 = seed + 10; self.f11 = seed + 11
        self.f12 = seed + 12; self.f13 = seed + 13; self.f14 = seed + 14; self.f15 = seed + 15
        self.f16 = seed + 16; self.f17 = seed + 17; self.f18 = seed + 18; self.f19 = seed + 19
        self.f20 = seed + 20; self.f21 = seed + 21; self.f22 = seed + 22; self.f23 = seed + 23

def make_kind(tag):
    scope = {'Record': Record}
    exec('class Kind%d(Record):\n    pass\n' % tag, scope)
    return scope['Kind%d' % tag]

kinds = [make_kind(tag)(tag * 100) for tag in range(10)]
total = 0
for i in range(4000):
    rec = kinds[i % 10]
    total += rec.f0 + rec.f17 + rec.f23
    rec.f17 += 1
assert total == sum((k * 100) * 3 + 17 + 23 for k in range(10)) * 400 + sum(range(400)) * 10

# a subclass instance has its own arena: tables do not leak between types
class Other(Wide):
    pass
other = build(30, Other)
for _ in range(10):
    check(other, 30)
    check(objs[18], 18)

print('ok')
