# A name bound anywhere in a function is local in all of it.
shared = 'global'

def unbound(action):
    try:
        action()
    except UnboundLocalError as e:
        assert isinstance(e, NameError)
        return str(e)
    return None

MESSAGE = "cannot access local variable '%s' where it is not associated with a value"

# a read placed before the assignment in a loop body sees the previous pass
def loop_later():
    out = []
    for i in range(4):
        if i > 0:
            out.append(prev)
        prev = i * 10
    return out
assert loop_later() == [0, 10, 20]

def while_later():
    n = 0
    while n < 4:
        if n:
            total = total + n
        else:
            total = 0
        n += 1
    return total
assert while_later() == 6

def nested_loops():
    seen = []
    for i in range(3):
        for j in range(2):
            if i or j:
                seen.append(last)
            last = (i, j)
    return seen
assert nested_loops() == [(0, 0), (0, 1), (1, 0), (1, 1), (2, 0)]

def hot_carry():
    total = 0
    for i in range(20000):
        if i:
            total += carry
        carry = i & 3
    return total
assert hot_carry() == sum(i & 3 for i in range(19999))

def carry_float():
    acc = 0.0
    for i in range(5000):
        if i > 0:
            acc += previous * 0.5
        previous = float(i)
    return acc
assert carry_float() == sum(float(i) * 0.5 for i in range(4999))

# the global of the same name is never read
def read_then_assign():
    value = shared
    shared = 1
    return value
assert unbound(read_then_assign) == MESSAGE % 'shared'

def augmented():
    shared += 'x'
assert unbound(augmented) == MESSAGE % 'shared'

def for_target():
    first = shared
    for shared in range(2):
        pass
    return first
assert unbound(for_target) == MESSAGE % 'shared'

def except_target():
    first = shared
    try:
        raise ValueError('v')
    except ValueError as shared:
        pass
    return first
assert unbound(except_target) == MESSAGE % 'shared'

class Manager:
    def __enter__(self):
        return 1
    def __exit__(self, *args):
        return False

def with_target():
    first = shared
    with Manager() as shared:
        pass
    return first
assert unbound(with_target) == MESSAGE % 'shared'

def import_target():
    first = math
    import math
    return first
assert unbound(import_target) == MESSAGE % 'math'

def def_target():
    first = helper
    def helper():
        pass
    return first
assert unbound(def_target) == MESSAGE % 'helper'

def walrus_target():
    first = shared
    if (shared := 3):
        pass
    return first
assert unbound(walrus_target) == MESSAGE % 'shared'

def unpack_target():
    first = left
    left, right = 1, 2
    return first
assert unbound(unpack_target) == MESSAGE % 'left'

def builtin_shadowed():
    n = len([1])
    len = 3
    return n
assert unbound(builtin_shadowed) == MESSAGE % 'len'

def deleted():
    item = 1
    del item
    return item
assert unbound(deleted) == MESSAGE % 'item'

def conditional(flag):
    if flag:
        item = 1
    return item
assert conditional(True) == 1
assert unbound(lambda: conditional(False)) == MESSAGE % 'item'

def inner_function():
    outer_value = 1
    def inner():
        first = outer_value
        outer_value = 2
        return first
    return inner()
assert unbound(inner_function) == MESSAGE % 'outer_value'

# the usual probe for "is it set yet" keeps working: UnboundLocalError is a NameError
def probe():
    try:
        cache
    except NameError:
        cache = {}
    cache['k'] = 1
    return cache
assert probe() == {'k': 1}

# what stays outside: declared globals, names never bound here, comprehension targets
counter = 0
def declared_global():
    global counter
    counter = counter + 5
    return counter
assert declared_global() == 5 and counter == 5

def reads_global():
    return shared + '!'
assert reads_global() == 'global!'

def comprehension_target():
    first = shared
    squares = [shared * shared for shared in range(4)]
    return first, squares
assert comprehension_target() == ('global', [0, 1, 4, 9])

def generator_target():
    first = shared
    doubled = list(shared * 2 for shared in range(3))
    return first, doubled
assert generator_target() == ('global', [0, 2, 4])

def dict_comprehension_target():
    first = shared
    table = {shared: shared + 1 for shared in range(2)}
    return first, table
assert dict_comprehension_target() == ('global', {0: 1, 1: 2})

def comprehension_then_local():
    doubled = [n * 2 for n in range(3)]
    n = len(doubled)
    return doubled, n
assert comprehension_then_local() == ([0, 2, 4], 3)

def generator_function():
    for i in range(3):
        if i:
            yield before
        before = i
assert list(generator_function()) == [0, 1]

def parameters(a, b=2, *rest, c=3, **more):
    total = a + b + c
    a = total
    return a, rest, more
assert parameters(1) == (6, (), {})

print('ok')
