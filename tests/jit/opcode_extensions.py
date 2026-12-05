import gc


def invert(x):
    return ~x


def power(x, y):
    return x ** y


def unpack(x):
    a, b, c = x
    return a, b, c


def unpack_star(x):
    a, *rest = x
    return a, rest


for i in range(100):
    assert invert(i) == -i - 1
    assert power(3, 5) == 243
    assert power(4.0, 0.5) == 2.0
    assert unpack([1, 2, 3]) == (1, 2, 3)
    assert unpack((4, 5, 6)) == (4, 5, 6)
    assert unpack_star([1, 2, 3]) == (1, [2, 3])
    assert unpack_star((1,)) == (1, [])

assert invert(-9223372036854775807 - 1) == 9223372036854775807
assert invert(9223372036854775807) == -9223372036854775807 - 1
assert power(2, -3) == 0.125
assert power(0, 0) == 1

events = []


class Number:
    def __invert__(self):
        gc.collect()
        events.append('invert')
        return 17

    def __pow__(self, other):
        gc.collect()
        events.append('pow')
        return other + 100

    def __rpow__(self, other):
        events.append('rpow')
        return other + 200


assert invert(Number()) == 17
assert power(Number(), 3) == 103
assert power(3, Number()) == 203
assert events == ['invert', 'pow', 'rpow']


class Failure:
    def __invert__(self):
        raise ValueError('invert failed')

    def __pow__(self, other):
        raise ValueError('power failed')


for f, args in [(invert, (Failure(),)), (power, (Failure(), 2)),
                (unpack, ([1, 2],)), (unpack, ([1, 2, 3, 4],)),
                (unpack_star, ([],))]:
    try:
        f(*args)
        assert False
    except ValueError:
        pass

for f, args in [(invert, (1.0,)), (unpack, (123,)), (unpack_star, (123,))]:
    try:
        f(*args)
        assert False
    except (TypeError, AttributeError):
        pass

# Destinations remain rooted across a later call/collection, and starred
# unpack creates a fresh list on every invocation.
objects = [Number(), Number(), Number()]
a, b, c = unpack(objects)
gc.collect()
assert a is objects[0] and b is objects[1] and c is objects[2]
first = unpack_star(objects)[1]
second = unpack_star(objects)[1]
first.append(42)
assert len(second) == 2

