import operator

operations = [
    ('add', '+=', '+'), ('sub', '-=', '-'), ('mul', '*=', '*'),
    ('truediv', '/=', '/'), ('floordiv', '//=', '//'), ('mod', '%=', '%'),
    ('pow', '**=', '**'), ('matmul', '@=', '@'),
    ('lshift', '<<=', '<<'), ('rshift', '>>=', '>>'),
    ('and', '&=', '&'), ('or', '|=', '|'), ('xor', '^=', '^'),
]

def make_hook(name, result):
    def hook(self, other):
        calls.append((name, other))
        return result
    return hook

for name, augmented, binary in operations:
    scope = {}
    exec('def apply(a, b):\n    a ' + augmented + ' b\n    return a\n', scope)
    apply = scope['apply']
    class Number:
        pass
    class Derived(Number):
        pass
    setattr(Number, '__i' + name + '__', make_hook('inplace', 123))
    setattr(Number, '__' + name + '__', make_hook('binary', 456))
    calls = []
    a = Derived()
    # Instance attributes do not participate in implicit special dispatch.
    setattr(a, '__i' + name + '__', lambda b: -1)
    for i in range(300):
        assert apply(a, 2) == 123
    assert calls[-1] == ('inplace', 2)
    calls = []
    setattr(Number, '__i' + name + '__', make_hook('inplace', NotImplemented))
    assert apply(a, 2) == 456
    assert calls == [('inplace', 2), ('binary', 2)]
    calls = []
    delattr(Number, '__i' + name + '__')
    assert apply(a, 2) == 456
    assert calls == [('binary', 2)]
    class Right:
        pass
    setattr(Right, '__r' + name + '__', make_hook('reflected', 789))
    setattr(Number, '__' + name + '__', make_hook('binary', NotImplemented))
    calls = []
    right = Right()
    assert apply(a, right) == 789
    assert calls == [('binary', right), ('reflected', a)]

class Counter:
    def __init__(self):
        self.n = 0
    def __iadd__(self, other):
        self.n += other
        return self
    def __add__(self, other):
        return -100

counter = Counter()
alias = counter
for i in range(1000):
    counter += 2
assert counter is alias and counter.n == 2000
assert counter + 1 == -100

class Container:
    def __init__(self):
        self.value = Counter()
        self.gets = 0
        self.sets = 0
    def __getitem__(self, key):
        self.gets += 1
        return self.value
    def __setitem__(self, key, value):
        self.sets += 1
        self.value = value

container = Container()
evaluations = []
def receiver():
    evaluations.append('receiver')
    return container
def index():
    evaluations.append('index')
    return 0
receiver()[index()] += 5
assert evaluations == ['receiver', 'index']
assert container.gets == 1 and container.sets == 1
assert container.value.n == 5

class PropertyTarget:
    def __init__(self):
        self.saved = Counter()
    @property
    def value(self):
        evaluations.append('get')
        return self.saved
    @value.setter
    def value(self, new):
        evaluations.append('set')
        self.saved = new
p = PropertyTarget()
evaluations = []
p.value += 3
assert evaluations == ['get', 'set'] and p.saved.n == 3

class Fail:
    def __iadd__(self, other):
        raise ValueError('no fallback')
    def __add__(self, other):
        assert False
original = Fail()
f = original
try:
    f += 1
    assert False
except ValueError:
    pass
assert f is original

class Static:
    @staticmethod
    def __iadd__(other):
        return other + 10
s = Static()
s += 2
assert s == 12

class InplaceDescriptor:
    def __get__(self, obj, owner):
        return lambda other: obj.n + other
class BoundInplace:
    __iadd__ = InplaceDescriptor()
    def __init__(self):
        self.n = 30
b = BoundInplace()
b += 4
assert b == 34

class ClassInplace:
    @classmethod
    def __iadd__(cls, other):
        return cls, other
c = ClassInplace()
c += 7
assert c == (ClassInplace, 7)

# Native mutable sequences retain their identity and shallow references.
a = [1, 2]
b = a
a += (3, 4)
assert a is b and b == [1, 2, 3, 4]
a += a
assert a is b and a == [1, 2, 3, 4, 1, 2, 3, 4]
a *= 2
assert a is b and len(b) == 16
a *= 0
assert a is b and b == []
a = [[]]
b = a
a *= 3
assert a is b and a[0] is a[1] and a[1] is a[2]
a = [1]
a += (i for i in range(3))
assert a == [1, 0, 1, 2]
assert operator.ipow(2, 5) == 32
print('inplace hooks ok')
