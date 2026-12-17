# Three-address attribute forms (interpreter-only builds): LOAD_ATTR,
# LOAD_METHOD and STORE_ATTR name their object register directly instead of
# copying it into an in-place operand or a contiguous window. The semantics
# must be identical to the in-place forms, including aliasing and errors.


class Node:
    def __init__(self, value, next=None):
        self.value = value
        self.next = next


def walk(node):
    # LOAD_ATTR retargeted into the same local it reads: node = node.next
    total = 0
    while node is not None:
        total += node.value
        node = node.next
    return total


chain = None
for i in range(10):
    chain = Node(i, chain)
assert walk(chain) == 45


def swap_fields(a, b):
    # Values and objects come from different locals: no window to build.
    a.value, b.value = b.value, a.value
    a.next = b
    return a.next.value


x, y = Node(1), Node(2)
assert swap_fields(x, y) == 1 and x.value == 2 and x.next is y


class Field:
    def __init__(self):
        self.log = []

    def __get__(self, obj, owner):
        if obj is None:
            return self
        self.log.append('get')
        return obj._v

    def __set__(self, obj, value):
        self.log.append('set')
        obj._v = value


class Box:
    f = Field()

    def __init__(self):
        self._v = 0


def use_descriptor(box, n):
    total = 0
    for i in range(n):
        box.f = i
        total += box.f
    return total


box = Box()
assert use_descriptor(box, 5) == 10
assert Box.f.log == ['set', 'get'] * 5


class Dynamic:
    def __getattr__(self, name):
        return 'dyn:' + name


def dynamic(d, v):
    d.alpha = v
    return d.beta, d.alpha


d = Dynamic()
assert dynamic(d, 3) == ('dyn:beta', 3)


class Counter:
    def __init__(self):
        self.n = 0

    def bump(self, k):
        self.n += k
        return self

    @property
    def doubled(self):
        return self.n * 2


def methods(c):
    # LOAD_METHOD from a local, chained calls and a property read.
    c.bump(1).bump(2)
    m = c.bump
    m(3)
    return c.doubled


assert methods(Counter()) == 12


def missing(obj):
    return obj.does_not_exist


try:
    missing(Node(0))
    raise AssertionError('expected AttributeError')
except AttributeError:
    pass


# A body with more than 256 distinct names forces the in-place fallback for
# names whose index does not fit the three-address B field.
names = ['a%d' % i for i in range(300)]
src = 'def many(o):\n'
src += ''.join(['    o.%s = %d\n' % (n, i) for i, n in enumerate(names)])
src += '    return o.%s + o.%s + o.%s\n' % (names[0], names[255], names[299])
ns = {}
exec(src, ns)


class Bag:
    pass


assert ns['many'](Bag()) == 0 + 255 + 299
print('HIR three-address attribute forms: ok')
