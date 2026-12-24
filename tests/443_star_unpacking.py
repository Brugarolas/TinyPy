# `*x` takes any iterable, in calls and in list / tuple / set displays;
# `**x` merges mappings in dict displays. Runs unchanged on CPython.

def collect(*args):
    return args

def gen(n):
    for i in range(n):
        yield i * i


# ---- calls: anything iterable after `*`
assert collect(*range(3)) == (0, 1, 2)
assert collect(*gen(4)) == (0, 1, 4, 9)
assert collect(*'abc') == ('a', 'b', 'c')
assert collect(*{1: 'x', 2: 'y'}) == (1, 2)
assert sorted(collect(*{3, 1, 2})) == [1, 2, 3]
assert collect(*map(str, [1, 2])) == ('1', '2')
assert collect(0, *(x * 2 for x in range(3)), 9) == (0, 0, 2, 4, 9)
assert collect(*range(2), *gen(2), *[7], *(8,)) == (0, 1, 0, 1, 7, 8)
assert collect(*{'k': 1}.items()) == (('k', 1),)
assert collect(*[]) == () and collect(*range(0)) == ()
assert max(*gen(5)) == 16
assert '-'.join(collect(*'xyz')) == 'x-y-z'

def named(a, b=2, *rest, c=3):
    return a, b, rest, c

assert named(*range(1)) == (0, 2, (), 3)
assert named(*range(4), c=9) == (0, 1, (2, 3), 9)

class Counter:
    def __init__(self, n):
        self.n = n
    def __iter__(self):
        return iter(range(self.n))

assert collect(*Counter(3)) == (0, 1, 2)

for bad in (5, None, 1.5):
    try:
        collect(*bad)
        raise AssertionError('expected TypeError')
    except TypeError:
        pass

# an iterable is consumed where it appears, before the arguments after it
log = []
def source():
    log.append('iterated')
    yield 1
def later():
    log.append('later')
    return 2
assert collect(*source(), later()) == (1, 2)
assert log == ['iterated', 'later']

# an error while iterating leaves the call unmade
def broken():
    yield 1
    raise KeyError('stop here')
called = []
try:
    collect(*broken(), called.append(1))
    raise AssertionError('expected KeyError')
except KeyError:
    pass
assert called == []

def hot_call():
    total = 0
    for i in range(2000):
        total += len(collect(*range(i % 5), i)) + sum(collect(*gen(3)))
    return total
assert hot_call() == sum(i % 5 + 1 + 5 for i in range(2000))


# ---- list, tuple and set displays
a = [1, 2]
b = (3,)
assert [*a, *b] == [1, 2, 3]
assert [0, *a, 9, *b, 10] == [0, 1, 2, 9, 3, 10]
assert [*range(3), 9] == [0, 1, 2, 9]
assert [*gen(3)] == [0, 1, 4]
assert [*'ab', *{'k': 1}] == ['a', 'b', 'k']
assert [*a] == a and [*a] is not a
assert [*[], *()] == []
assert (*a,) == (1, 2)
assert (*a, *b) == (1, 2, 3)
assert (0, *gen(2), 5) == (0, 0, 1, 5)
assert sorted({*a, 3, *b, 4}) == [1, 2, 3, 4]
assert {*'aab'} == {'a', 'b'}
assert len({*range(100), *range(50)}) == 100

t = *a, 9
assert t == (1, 2, 9)
t = 0, *a
assert t == (0, 1, 2)

def tail(seq):
    return *seq, 'end'
assert tail('ab') == ('a', 'b', 'end')

seen = []
for v in *a, *b, 4:
    seen.append(v)
assert seen == [1, 2, 3, 4]

nested = [[*a, [*b, *a]], (*b, (*a,))]
assert nested == [[1, 2, [3, 1, 2]], (3, (1, 2))]
assert [x * 2 for x in [*a, *b]] == [2, 4, 6]
assert [[*row, 0] for row in [a, b]] == [[1, 2, 0], [3, 0]]

# evaluation order is left to right
order = []
def note(tag, value):
    order.append(tag)
    return value
assert [note('a', 1), *note('b', [2]), note('c', 3), *note('d', (4,))] == [1, 2, 3, 4]
assert order == ['a', 'b', 'c', 'd']

# typed lists keep working through a display
ints = [1, 2, 3]
floats = [1.5, 2.5]
assert [*ints, *ints] == [1, 2, 3, 1, 2, 3]
assert [*floats, 3] == [1.5, 2.5, 3]
assert [*ints, *floats, 'x'] == [1, 2, 3, 1.5, 2.5, 'x']

# long displays: many plain items around the starred ones, and many pieces
big = list(range(300))
assert [*big, *big] == big + big
wide = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
        25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
        48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70,
        *a, 71, 72, 73]
assert wide == list(range(71)) + [1, 2, 71, 72, 73]
many = [*a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0,
        *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0,
        *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0,
        *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0]
assert many == [1, 2, 0] * 40
many_t = (*a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0,
          *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0,
          *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, *a, 0, 7)
assert many_t == (1, 2, 0) * 30 + (7,)

for bad in (5, None):
    try:
        [*bad]
        raise AssertionError('expected TypeError')
    except TypeError:
        pass


# ---- dict displays
d1 = {'x': 1, 'y': 2}
d2 = {'y': 20, 'z': 30}
assert {**d1} == d1 and {**d1} is not d1
assert {**d1, **d2} == {'x': 1, 'y': 20, 'z': 30}
assert {**d2, **d1} == {'x': 1, 'y': 2, 'z': 30}
assert {'y': 0, **d1, 'x': 9} == {'y': 2, 'x': 9}
assert {**d1, 'w': 0, **d2, 'x': 5} == {'x': 5, 'y': 20, 'w': 0, 'z': 30}
assert list({**d1, 'w': 0, **d2}) == ['x', 'y', 'w', 'z']
assert {**{}} == {} and {**{}, **{}} == {}
assert {**{1: 'a'}, 2: 'b'} == {1: 'a', 2: 'b'}

def with_defaults(**overrides):
    return {'debug': False, 'level': 1, **overrides}
assert with_defaults(level=3) == {'debug': False, 'level': 3}

for bad in (5, [1, 2], 'ab'):
    try:
        {**bad}
        raise AssertionError('expected TypeError')
    except TypeError:
        pass

def hot_display():
    total = 0
    for i in range(2000):
        row = [i, *a, *b]
        pair = (*row, i)
        merged = {**d1, 'i': i}
        total += len(row) + len(pair) + len(merged) + pair[-1]
    return total
assert hot_display() == sum(4 + 5 + 3 + i for i in range(2000))


# ---- every scope reaches the display builtins
class Holder:
    items = [*a, *b]
    pair = (*b, 0)
    table = {**d1, 'k': 0}

    def more(self, extra):
        return [*self.items, *extra], {**self.table, **extra}

assert Holder.items == [1, 2, 3] and Holder.pair == (3, 0)
assert Holder.table == {'x': 1, 'y': 2, 'k': 0}
assert Holder().more({'z': 9}) == ([1, 2, 3, 'z'], {'x': 1, 'y': 2, 'k': 0, 'z': 9})

def closure(prefix):
    def inner(*rest):
        return (*prefix, *rest)
    return inner

assert closure('ab')(1, 2) == ('a', 'b', 1, 2)
assert (lambda *xs: [*xs, *xs])(1, 2) == [1, 2, 1, 2]
scope = {}
exec('r = [*range(2), *"x"]', scope)
assert scope['r'] == [0, 1, 'x']
assert eval('(*a, *b)') == (1, 2, 3)


# ---- rejected forms
def rejected(src):
    try:
        exec(src, {})
    except SyntaxError:
        return True
    return False

assert rejected('x = [**{}]')
assert rejected('x = (**{}, 1)')
assert rejected('x = {1, **{}}')
assert rejected('x = {**{}, 1}')
assert rejected('x = {*[1]: 2}')

print('ok')
