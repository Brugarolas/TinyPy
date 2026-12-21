# A tracing collector finalizes on collection, rather than on `del` itself.
import gc

events = []
saved = []

class Finalized:
    def __init__(self, n):
        self.n = n
        self.payload = ['alive', n]
    def __del__(self):
        assert self.payload == ['alive', self.n]
        events.append(self.n)

def drop(n, cycle=False):
    obj = Finalized(n)
    if cycle:
        obj.cycle = obj

drop(1)
gc.collect()
assert events == [1]
gc.collect()
assert events == [1]
drop(2, True)
gc.collect()
assert sorted(events) == [1, 2]

# Every finalizer sees an intact graph, including cyclic peers and containers.
class Peer:
    def __init__(self, n):
        self.n = n
    def __del__(self):
        assert self.peer.peer is self
        assert self.peer.n != self.n
        events.append(self.n)

def peers():
    a = Peer(3)
    b = Peer(4)
    a.peer = b
    b.peer = a
peers()
gc.collect()
assert sorted(events) == [1, 2, 3, 4]

class Resurrected(Finalized):
    def __del__(self):
        events.append(self.n)
        saved.append(self)

def resurrect():
    obj = Resurrected(5)
    obj.cycle = obj
resurrect()
gc.collect()
assert events.count(5) == 1 and saved[0].payload == ['alive', 5]
saved.clear()
gc.collect()
gc.collect()
assert events.count(5) == 1

# Methods inherited from a base and added to an existing class are honored.
class Child(Finalized):
    pass
def inherited():
    obj = Child(6)
inherited()
gc.collect()
assert events.count(6) == 1

class Late:
    pass
class LateChild(Late):
    pass

def late_del(self):
    events.append(self.n)

def late():
    obj = LateChild()
    obj.n = 7
    gc.collect()  # register an already old instance when the hook is added
    Late.__del__ = late_del
    assert obj.n == 7
late()
gc.collect()
assert events.count(7) == 1

def removed():
    obj = LateChild()
    obj.n = 8
    del Late.__del__
removed()
gc.collect()
assert 8 not in events

# Finalizers may allocate and request collection. Nested collection is safe.
class Allocating:
    def __del__(self):
        junk = [[i] for i in range(2000)]
        assert len(junk) == 2000
        gc.collect()
        events.append(9)
def allocate():
    obj = Allocating()
allocate()
gc.collect()
assert events.count(9) == 1

# The collector ignores finalizer errors and preserves an active exception.
class Raising:
    def __del__(self):
        events.append(10)
        raise ValueError('expected finalizer error')
def raising():
    obj = Raising()
raising()
try:
    raise KeyError('outer')
except KeyError:
    gc.collect()
    try:
        raise
    except KeyError as exc:
        assert str(exc) == "'outer'"
assert events.count(10) == 1

def instance_hook():
    obj = LateChild()
    obj.__del__ = lambda: events.append(11)
instance_hook()
gc.collect()
assert 11 not in events

# Wide shapes own external storage, which must outlive the Python destructor.
class Wide:
    def __init__(self):
        for i in range(20):
            setattr(self, 'x' + str(i), ['live', i])
    def __del__(self):
        assert self.x0 == ['live', 0] and self.x19 == ['live', 19]
        events.append(12)
def wide():
    obj = Wide()
    obj.cycle = obj
wide()
gc.collect()
assert events.count(12) == 1
gc.collect()

# A large batch must finalize each instance once, across minor and major GCs.
def batch():
    values = [Finalized(100 + i) for i in range(400)]
    for obj in values:
        obj.cycle = obj
batch()
if hasattr(gc, 'collect_minor'):
    gc.collect_minor()
gc.collect()
assert sorted(n for n in events if n >= 100) == list(range(100, 500))
gc.collect()
assert len([n for n in events if n >= 100]) == 400

class DelDescriptor:
    def __get__(self, obj, owner):
        return lambda: events.append(obj.n)
class DescriptorFinalizer:
    __del__ = DelDescriptor()
    def __init__(self):
        self.n = 13

def descriptor_finalizer():
    obj = DescriptorFinalizer()
descriptor_finalizer()
gc.collect()
assert events.count(13) == 1

# Installing __del__ invalidates already warmed allocation-elimination plans.
class HotPoint:
    def __init__(self, n):
        self.n = n

def churn_points(n):
    total = 0
    for i in range(n):
        point = HotPoint(i)
        total += point.n
    return total

def point_del(self):
    events.append(20 + self.n)

assert churn_points(2000) == 1999000
HotPoint.__del__ = point_del
assert churn_points(5) == 10
gc.collect()
assert [n for n in events if 20 <= n < 25] == [20, 21, 22, 23, 24]
gc.collect()
assert len([n for n in events if 20 <= n < 25]) == 5

print('python finalizers ok')
