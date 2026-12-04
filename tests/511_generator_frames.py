# Generators run as suspended register-VM frames: their registers, handlers
# and delegation state survive every suspension.

def counter(n):
    total = 0
    for i in range(n):
        received = yield i
        if received is not None:
            total += received
    return total

g = counter(3)
assert next(g) == 0
assert g.send(10) == 1
assert g.send(5) == 2
try:
    g.send(1)
    assert False
except StopIteration as e:
    assert e.value == 16

# can't send a value into a just-started generator
g = counter(2)
try:
    g.send(1)
    assert False
except TypeError:
    pass


# temporaries live across a yield in the middle of an expression
def mid_expression():
    a = 1
    b = (yield 'first') + (yield 'second') * 10 + a
    yield b

g = mid_expression()
assert next(g) == 'first'
assert g.send(2) == 'second'
assert g.send(3) == 33


# yield inside try: throw() lands in the generator's handler
def guarded():
    log = []
    while True:
        try:
            value = yield log
            log.append(value)
        except ValueError as e:
            log.append('caught ' + str(e))

g = guarded()
next(g)
g.send(1)
log = g.throw(ValueError('boom'))
assert log == [1, 'caught boom'], log
g.send(2)
assert log == [1, 'caught boom', 2]

# an exception the generator does not handle propagates and finishes it
def unguarded():
    yield 1
    yield 2

g = unguarded()
next(g)
try:
    g.throw(KeyError('k'))
    assert False
except KeyError:
    pass
try:
    next(g)
    assert False
except StopIteration:
    pass

# throw into a generator that never started raises at once
g = unguarded()
try:
    g.throw(IndexError)
    assert False
except IndexError:
    pass


# close() runs no more of the body once GeneratorExit escapes
closed = []
def closable():
    try:
        yield 1
        yield 2
    except GeneratorExit:
        closed.append(True)
        raise

g = closable()
next(g)
g.close()
assert closed == [True]
g.close()  # already closed


# yield from forwards next/send/throw and returns the delegate's value
def inner():
    got = []
    try:
        while True:
            got.append((yield len(got)))
    except ValueError:
        return got

def outer():
    result = yield from inner()
    yield ('done', result)

g = outer()
assert next(g) == 0
assert g.send('a') == 1
assert g.send('b') == 2
assert g.throw(ValueError) == ('done', ['a', 'b'])

def delegate_list():
    yield from [1, 2, 3]
    return 'end'

def wrapper():
    r = yield from delegate_list()
    yield r

assert list(wrapper()) == [1, 2, 3, 'end']


# PEP 479: StopIteration raised in a generator body becomes RuntimeError
def leaks_stop():
    yield 1
    raise StopIteration

g = leaks_stop()
next(g)
try:
    next(g)
    assert False
except RuntimeError:
    pass


# a generator resumed while running is rejected
def reentrant():
    yield next(me)

me = reentrant()
try:
    next(me)
    assert False
except ValueError:
    pass


# generator methods keep self and many locals across suspensions
class Tree:
    def __init__(self, value, children=None):
        self.value = value
        self.children = children or []

    def walk(self):
        yield self.value
        for child in self.children:
            yield from child.walk()

tree = Tree(1, [Tree(2, [Tree(3)]), Tree(4)])
assert list(tree.walk()) == [1, 2, 3, 4]


def wide(n):
    a, b, c, d, e, f, g, h = 0, 1, 2, 3, 4, 5, 6, 7
    for i in range(n):
        yield a + b + c + d + e + f + g + h + i
        a, b, c, d, e, f, g, h = b, c, d, e, f, g, h, a

assert list(wide(3)) == [28, 29, 30]


# many live generators interleaved, with GC in between
import gc
gens = [counter(5) for _ in range(50)]
for step in range(5):
    for gen in gens:
        assert next(gen) == step
    gc.collect()

print('ok')
