"""Copies of objects and method checks in native regions.

A MOVE of an object (or a load of a global object) only names its source
until something observes the copy; method checks on receivers the region never
writes run once per entry. Changes made outside the region (holes) must be
seen on the way back in.
"""


class Counter:
    def bump(self, value):
        return value + 1


class Doubler:
    def bump(self, value):
        return value + 2


def plain(n, counter):
    total = 0
    for i in range(n):
        total = counter.bump(total)
    return total


for _ in range(30):
    assert plain(2000, Counter()) == 2000
    assert plain(2000, Doubler()) == 4000


# A value of another type makes the inlined body leave through a guard inside
# the call's window: the interpreter redoes the call with the receiver copy.
def drift(n, counter):
    total = 0
    for i in range(n):
        if i == n - 3:
            total = total + 0.5
        total = counter.bump(total)
    return total


for _ in range(30):
    assert drift(2000, Counter()) == 2000.5
assert drift(10, Counter()) == 10.5


# The class changes in a hole (a call the region does not inline): the check
# runs again on the way back in.
def patch_class(cls, i, at):
    if i == at:
        cls.bump = lambda self, value: value + 10
    return [i]


class Patched:
    def bump(self, value):
        return value + 1


def patched_loop(n, at):
    obj = Patched()
    total = 0
    for i in range(n):
        patch_class(Patched, i, at)
        total = obj.bump(total)
    return total


for _ in range(5):
    Patched.bump = lambda self, value: value + 1
    assert patched_loop(1000, 2000) == 1000
Patched.bump = lambda self, value: value + 1
assert patched_loop(1000, 600) == 600 + 10 * 400


# An instance attribute shadows the method from some iteration on.
def shadow(obj, i, at):
    if i == at:
        obj.bump = lambda value: value + 100
    return [i]


def shadow_loop(n, at):
    obj = Counter()
    total = 0
    for i in range(n):
        shadow(obj, i, at)
        total = obj.bump(total)
    return total


for _ in range(5):
    assert shadow_loop(1000, 5000) == 1000
assert shadow_loop(1000, 700) == 700 + 100 * 300


# A global receiver, reassigned outside the region.
receiver = Counter()


def swap_receiver(i, at):
    global receiver
    if i == at:
        receiver = Doubler()
    return [i]


def global_loop(n, at):
    total = 0
    for i in range(n):
        swap_receiver(i, at)
        total = receiver.bump(total)
    return total


for _ in range(5):
    receiver = Counter()
    assert global_loop(1000, 5000) == 1000
receiver = Counter()
assert global_loop(1000, 400) == 400 + 2 * 600


class Step:
    def __init__(self, k):
        self.k = k

    def bump(self, value):
        return value + self.k


# The source of a copy changes after the copy: the copy keeps the old object.
def rebind(n, first, second):
    total = 0
    a = first
    for i in range(n):
        b = a
        a = second if i % 2 == 0 else first
        total = b.bump(total)
    return total, a is first


for _ in range(30):
    assert rebind(2000, Step(1), Step(2)) == (1000 * 1 + 1000 * 2, True)


# Copies of different objects meet at a join.
def joined(n, first, second):
    total = 0
    for i in range(n):
        if i & 1:
            r = first
        else:
            r = second
        total = r.bump(total)
    return total, r is first


for _ in range(30):
    assert joined(2000, Step(1), Step(2)) == (1000 * 1 + 1000 * 2, True)


# A copy observed by an exit: a float total leaves inside the call's window.
def copy_exit(n, obj):
    total = 0
    for i in range(n):
        held = obj
        if i == n - 2:
            total = total + 0.25
        total = held.bump(total)
    return total, held is obj


for _ in range(30):
    assert copy_exit(2000, Step(3)) == (6000.25, True)


# A copy of a global that is rebound inside the loop.
shared = Counter()


def global_copy(n):
    global shared
    total = 0
    for i in range(n):
        held = shared
        shared = Doubler() if i == n // 2 else shared
        total = held.bump(total)
    return total, type(shared).__name__


for _ in range(5):
    shared = Counter()
    assert global_copy(2000) == (1001 + 2 * 999, 'Doubler')
