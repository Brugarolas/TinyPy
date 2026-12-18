# Non-speculative scalar truth, merge facts, and dead control flow.
# Run with and without the JIT and with TINYPY_HIR_GLOBAL_SSA=0.

def hir_not_literal():
    return not 0


def hir_not_merge(flag):
    return not (1 if flag else True)


def hir_not_mixed(flag):
    return not (0 if flag else True)


def hir_dead_branch():
    if False:
        return 'unreachable branch'
    else:
        return 17


def hir_dead_else():
    if True:
        return 23
    else:
        return 'unreachable else'


def hir_loop(n):
    total = 0
    for i in range(n):
        if True:
            total += i
        if False:
            total = -12345
    return total


assert hir_not_literal() is True
assert hir_not_merge(True) is False
assert hir_not_merge(False) is False
assert hir_not_mixed(True) is True
assert hir_not_mixed(False) is False
assert hir_dead_branch() == 17
assert hir_dead_else() == 23
assert hir_loop(100) == 4950
assert not None
assert not -0.0
assert not (not -7)

# Unknown truth may execute Python, throw, or have side effects.
events = []


class Truth:
    def __bool__(self):
        events.append('bool')
        return False


def hir_dynamic_truth(flag, obj):
    return not (1 if flag else obj)


assert hir_dynamic_truth(True, Truth()) is False
assert events == []
assert hir_dynamic_truth(False, Truth()) is True
assert events == ['bool']


class BadTruth:
    def __bool__(self):
        raise ValueError('truth')


caught = False
try:
    hir_dynamic_truth(False, BadTruth())
except ValueError:
    caught = True
assert caught

# Chained comparison must still execute the user-defined comparison.
# Exercise a false path and a true path.
class Comparable:
    def __lt__(self, other):
        events.append('bool')
        return False


def hir_chain(a):
    return not (a < 2 < 3)


assert hir_chain(1) is False
assert hir_chain(4) is True
assert hir_chain(Comparable()) is True
assert events == ['bool', 'bool']

# A type annotation is not a proof of runtime type.
def hir_annotated(value: int):
    return not value


assert hir_annotated(Truth()) is True
assert events == ['bool', 'bool', 'bool']

# Local reads must not be propagated across arbitrary Python calls.
def hir_rebind(value):
    value = value()
    return not value


assert hir_rebind(lambda: Truth()) is True
assert events == ['bool', 'bool', 'bool', 'bool']
# A comparison's return value can itself be a user object.
class DynamicCompare:
    def __lt__(self, other):
        return Truth()


def hir_compare_result(value):
    return not (value < 1)


assert hir_compare_result(DynamicCompare()) is True
assert len(events) == 5

# TinyPy allows patching builtin magic methods. A fresh exact list is not
# enough to prove the result of its truth conversion.
import gc
if hasattr(gc, 'setup_debug_callback'):
    def hir_list_truth():
        return not [1]

    for i in range(50):
        assert hir_list_truth() is False
    old_len = list.__len__
    list.__len__ = lambda self: 0
    result = hir_list_truth()
    list.__len__ = old_len
    assert result is True
    assert hir_list_truth() is False

print('HIR global SSA: ok')
