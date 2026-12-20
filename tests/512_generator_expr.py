# Generator expressions have a private scope and defer work after creating
# the outermost iterator. This file also runs unchanged on CPython.
import gc

value = 'outside'
g = (value * 2 for value in range(5) if value % 2 == 0)
assert iter(g) is g
assert list(g) == [0, 4, 8]
assert value == 'outside'
assert list(g) == []
assert sum(value * value for value in range(5)) == 30
assert tuple(value for value in range(3)) == (0, 1, 2)
assert '|'.join(str(value) for value in range(3)) == '0|1|2'
assert any(value > 2 for value in range(5))
assert all(value < 5 for value in range(5))
assert list(_ for _ in range(3)) == [0, 1, 2]
assert list((x, y) for x in range(4) if x > 0 if x < 3
            for y in range(x) if y % 2 == 0) == [(1, 0), (2, 0)]
assert list(a + b for a, b in [(1, 2), (3, 4)]) == [3, 7]
assert list((a, rest) for a, *rest in [(1, 2, 3), (4,)]) == [(1, [2, 3]), (4, [])]
assert list(tuple(y for y in range(x)) for x in range(4)) == [(), (0,), (0, 1), (0, 1, 2)]


def consume(values, suffix):
    return list(values), suffix


assert consume((x for x in range(2)), 7) == ([0, 1], 7)


class LoggedIterator:
    def __init__(self, log):
        self.log = log
        self.i = 0

    def __iter__(self):
        self.log.append('iter')
        return self

    def __next__(self):
        self.log.append('next')
        if self.i == 3:
            raise StopIteration
        value = self.i
        self.i += 1
        return value


def factory(log):
    log.append('factory')
    return LoggedIterator(log)


def transform(value, log):
    log.append(('body', value))
    return value * 2


log = []
g = (transform(x, log) for x in factory(log))
assert log == ['factory', 'iter']
assert next(g) == 0
assert log == ['factory', 'iter', 'next', ('body', 0)]
assert g.send(123) == 2
assert next(g) == 4
g.close()
assert next(g, 'finished') == 'finished'

# Acquiring the outer iterator fails immediately; body errors are deferred.
try:
    g = (x for x in None)
    assert False
except TypeError:
    pass
g = (1 / x for x in [0])
try:
    next(g)
    assert False
except ZeroDivisionError:
    pass
assert next(g, 'finished') == 'finished'
g = (x for x in range(3))
try:
    g.send(1)
    assert False
except TypeError:
    pass
assert next(g) == 0
injected = ValueError('injected')
try:
    g.throw(injected)
    assert False
except ValueError as exc:
    assert exc is injected
assert next(g, 'finished') == 'finished'

# The outer iterable is fixed at creation; free bindings are read lazily.
def delayed(items):
    factor = 2
    result = (factor * x for x in items)
    factor = 5
    items = [99]
    return result


assert list(delayed([1, 2])) == [5, 10]


def late_binding():
    result = (name for _ in range(2))
    name = 'late'
    return result


assert list(late_binding()) == ['late', 'late']


def through_function():
    factor = 1
    def middle():
        return (factor + x for x in range(2))
    factor = 4
    return middle()


assert list(through_function()) == [4, 5]
functions = list((lambda: x) for x in range(3))
assert [fn() for fn in functions] == [2, 2, 2]
functions = list((lambda: (lambda: x))() for x in range(3))
assert [fn() for fn in functions] == [2, 2, 2]
inners = list((x + y for y in range(2)) for x in range(2))
assert [list(inner) for inner in inners] == [[1, 2], [1, 2]]


def suspended_outer():
    factor = 2
    result = (factor * x for x in [1, 2])
    yield result
    factor = 7
    yield None


outer = suspended_outer()
inner = next(outer)
assert next(inner) == 2
next(outer)
assert next(inner) == 14
outer.close()


def deleted_binding():
    binding = 1
    result = (binding for _ in range(1))
    del binding
    return result


g = deleted_binding()
try:
    next(g)
    assert False
except NameError:
    pass

# Assignment expressions bind the containing scope, not the iteration scope.
last = -1
g = ((last := x) for x in range(3))
assert last == -1
assert next(g) == 0 and last == 0
assert list(g) == [1, 2] and last == 2


def local_walrus():
    result = ((last := x) for x in range(3))
    assert 'last' not in locals()
    assert next(result) == 0
    assert last == 0
    assert list(result) == [1, 2]
    return last


assert local_walrus() == 2

# Class locals are visible to the outer iterable, but not the generator body.
class_items = ['global']
class WithGenerator:
    class_items = [1, 2]
    values = (class_items for _ in class_items)
assert list(WithGenerator.values) == [['global'], ['global']]


class MethodGenerator:
    def values(self):
        self.factor = 2
        result = (self.factor * x for x in range(3))
        self.factor = 5
        return result


instance = MethodGenerator()
g = instance.values()
instance.factor = 7
assert list(g) == [0, 7, 14]

# Escaping generators/lambdas retain used cells, not every local or iterator.
class Unused:
    pass


def make_escape():
    unused = Unused()
    used = ['retained']
    return (used for _ in range(2))


g = make_escape()
gc.collect()
first = next(g)
gc.collect()
assert next(g) is first
assert first == ['retained']

# Construction stays bounded for a large iterable and does not advance it.
g = (x for x in range(1000000000))
assert next(g) == 0
assert next(g) == 1
g.close()

for bad in (
    '(x for 1 in [1])',
    '(x for x [1])',
    '(x for x in)',
    '(x, y for x in [1])',
    'sum(1, x for x in [1])',
    'sum(x for x in [1],)',
    'sum(x for x in [1], 0)',
    '(**x for x in [{}])',
    '((yield x) for x in [1])',
    '((yield from [1]) for x in [1])',
    '((x := 1) for x in [1])',
    '(x for x in (items := [1]))',
):
    try:
        compile(bad, '<bad-genexpr>', 'eval')
        assert False, bad
    except SyntaxError:
        pass

print('generator expressions: ok')
