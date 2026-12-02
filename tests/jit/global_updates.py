import gc

events = []


class Number:
    def __add__(self, value):
        events.append(counter is self)
        gc.collect()
        return value + 40


class BadNumber:
    def __add__(self, value):
        events.append(value)
        raise ValueError('addition')


def increment(n):
    global counter
    for i in range(n):
        counter += 1
    return counter


def decrement(n):
    global counter
    for i in range(n):
        counter -= 3
    return counter


def multiply(n):
    global counter
    for i in range(n):
        counter *= 2
    return counter


for i in range(60):
    counter = 0
    assert increment(50) == 50
    assert decrement(10) == 20
    assert multiply(4) == 320

counter = 1.5
assert increment(3) == 4.5
counter = Number()
assert increment(1) == 41
assert events == [True]
events.clear()
counter = BadNumber()
old = counter
try:
    increment(1)
    assert False
except ValueError:
    pass
assert counter is old
assert events == [1]

# Overflow returns to ordinary arithmetic without first changing the binding.
large = 9223372036854775807
counter = large
assert increment(1) == large + 1
counter = large
assert multiply(1) == large * 2

# Deletion/recreation and namespace growth invalidate cached indices.
del counter
try:
    increment(1)
    assert False
except NameError:
    pass
counter = 10
for i in range(1000):
    globals()['temporary_global_' + str(i)] = i
assert increment(1) == 11

# Builtin lookups must not be mistaken for an existing writable global slot.
sum = 10


def increment_sum():
    global sum
    sum += 1
    return sum


for i in range(60):
    assert increment_sum() == 11 + i
del sum
try:
    increment_sum()
    assert False
except TypeError:
    pass
assert sum([1, 2, 3]) == 6

# Ordinary global reads after the update see the committed result.
counter = 0
assert increment(10000) == 10000
assert counter == 10000
