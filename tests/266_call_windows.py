import gc
import sys
import traceback


def identity(value):
    return value


def collect(value):
    gc.collect()
    return value


def gather(a, b, c, d):
    return a, b, c, d


def wide(value):
    # More registers than collect(): its collection must not leave stale roots
    # in the dead end of the caller's window when that window is restored.
    result = gather([value], [value + 1], [value + 2], [value + 3])
    collect(None)
    gc.collect()
    return result


def nested(value):
    # Earlier operands and nested callables stay live across inner calls.
    return gather([value], collect([value + 1]),
                  gather(identity([value + 2]), collect([value + 3]),
                         identity([value + 4]), collect([value + 5])),
                  collect([value + 6]))


class Receiver:
    def self_value(self):
        return self

    def argument(self, value):
        return value


def literals(which):
    # Exercise all supported trivial-return shapes through one polymorphic site.
    return which()


choices = [lambda: None, lambda: True, lambda: False, lambda: 123,
           lambda: -321, lambda: 'literal', lambda: 1.25, lambda: ...]
expected = [None, True, False, 123, -321, 'literal', 1.25, ...]
receiver = Receiver()
for i in range(80):
    assert wide(i) == ([i], [i + 1], [i + 2], [i + 3])
    assert nested(i) == ([i], [i + 1], ([i + 2], [i + 3], [i + 4], [i + 5]), [i + 6])
    value = [i]
    assert receiver.self_value() is receiver
    assert receiver.argument(value) is value
    assert Receiver.argument(receiver, value) is value
    for fn, want in zip(choices, expected):
        # Warm each target before changing it, testing cache replacement too.
        for j in range(8):
            assert literals(fn) == want


def fail(value):
    gc.collect()
    raise ValueError(value)


def recover(value):
    saved = [value]
    try:
        gather(saved, fail(value), [2], [3])
    except ValueError as exc:
        assert exc.args[0] == value
        text = traceback.format_exc()
        assert text.count('in fail') == 1
        assert text.count('in recover') == 1
    gc.collect()
    return collect(saved)


for i in range(60):
    assert recover(i) == [i]


# ICs must not keep an old return descriptor when discarded function and
# declaration addresses are recycled by the allocator after exec() and GC.
def invoke(fn, value):
    return fn(value)


for i in range(100):
    namespace = {}
    if i % 2:
        exec('def target(x):\n    return x + 100\n', namespace)
    else:
        exec('def target(x):\n    return x\n', namespace)
    for j in range(12):
        assert invoke(namespace['target'], j) == j + (100 if i % 2 else 0)
    namespace = None
    gc.collect()


# Recursion accounting agrees for a trivial callee and one that needs a frame.
def framed_identity(value):
    if value:
        return value
    return None


def descend(n, leaf):
    if n == 0:
        return leaf(7)
    return descend(n - 1, leaf)


limit = sys.getrecursionlimit()
sys.setrecursionlimit(40)
outcomes = []
for leaf in [identity, framed_identity]:
    row = []
    for n in range(50):
        try:
            assert descend(n, leaf) == 7
            row.append(True)
        except RecursionError:
            row.append(False)
    outcomes.append(row)
sys.setrecursionlimit(limit)
assert outcomes[0] == outcomes[1]
assert True in outcomes[0] and False in outcomes[0]


# A function called in a class body must preserve the class under construction.
for i in range(40):
    class Defined:
        first = collect([i])
        second = collect([i + 1])
    assert Defined.first == [i] and Defined.second == [i + 1]

print('ok')
