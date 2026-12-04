# Star-argument calls expand on the value stack: the expanded argument count
# is not limited by a fixed buffer.

def count(*args, **kwargs):
    return len(args), len(kwargs)

def total(*args):
    s = 0
    for x in args:
        s += x
    return s

big = list(range(500))
assert count(*big) == (500, 0)
assert total(*big) == sum(big)
assert total(1, *big, 2, *tuple(big)) == 3 + 2 * sum(big)

kwargs = {}
for i in range(200):
    kwargs['k' + str(i)] = i
assert count(**kwargs) == (0, 200)
assert count(1, 2, *big, a=1, **kwargs) == (502, 201)

def named(a, b, *rest, **extra):
    return a, b, rest, extra

assert named(*[1, 2]) == (1, 2, (), {})
assert named(*[1, 2, 5, 6], **{'d': 7, 'z': 8}) == (1, 2, (5, 6), {'d': 7, 'z': 8})

# errors
try:
    total(*5)
    assert False
except TypeError:
    pass
try:
    count(**[1])
    assert False
except TypeError:
    pass
try:
    count(**{1: 2})
    assert False
except TypeError:
    pass

# methods and bound calls
class Acc:
    def __init__(self):
        self.items = []
    def add(self, *xs):
        self.items.extend(xs)
        return len(self.items)

acc = Acc()
assert acc.add(*big) == 500
assert acc.add(*big[:10]) == 510

print('ok')
