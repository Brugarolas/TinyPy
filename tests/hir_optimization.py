# Non-speculative SCCP, DCE and dead local stores. Run with both JIT modes.


def hir_pruned_merge():
    return not (1 if True else 0)


def hir_nested_not():
    return not not not 0


def hir_identity(flag):
    return (None if flag else None) is None


def hir_identity_types(flag):
    return (True if flag else False) is 1


def hir_invert(flag):
    return ~(7 if flag else 7)


def hir_invert_dynamic(flag):
    return ~(7 if flag else 5)


def hir_short_taken():
    return 17 or missing_global


def hir_short_fall():
    return 0 or 19


def hir_short_and():
    return 0 and missing_global


def hir_short_and_fall():
    return 1 and 23


def hir_dead_store():
    x = 1; x = 2; x = 3; return x


def hir_live_store():
    x = 1; record(x); x = 2; return x


def hir_dce_effect():
    record(9) is None; return 6


def hir_unbound(flag):
    if flag:
        x = 1
    x is None; return 6


def hir_loop_dse(n):
    total = 0
    for i in range(n):
        x = 11; x = 17; x = 19; total += x + i
    return total


def hir_alias_store(a):
    # The old value of a must survive later assignments to the same local.
    a, b = 3, a
    return a, b


seen = []


def record(value):
    seen.append(value)


for i in range(50):
    assert hir_pruned_merge() is False
    assert hir_nested_not() is True
    assert hir_identity(True) is True
    assert hir_identity(False) is True
    assert hir_identity_types(True) is False
    assert hir_identity_types(False) is False
    assert hir_invert(True) == -8
    assert hir_invert(False) == -8
    assert hir_invert_dynamic(True) == -8
    assert hir_invert_dynamic(False) == -6
    assert hir_short_taken() == 17
    assert hir_short_fall() == 19
    assert hir_short_and() == 0
    assert hir_short_and_fall() == 23
    assert hir_dead_store() == 3
    assert hir_alias_store(9) == (3, 9)
    assert hir_live_store() == 2
    assert hir_dce_effect() == 6
    assert hir_unbound(True) == 6
    assert hir_loop_dse(100) == 6850
assert seen == [1, 9] * 50
caught = False
try:
    hir_unbound(False)
except UnboundLocalError:
    caught = True
assert caught

# Width boundaries. Wide constants must retain the ordinary opcode unless
# the result can be encoded exactly as an immediate.
assert ~32767 == -32768
assert ~-32768 == 32767
assert ~32768 == -32769
assert ~-9223372036854775807 == 9223372036854775806


class Custom:
    def __invert__(self):
        seen.append(10)
        return 42

    def __bool__(self):
        seen.append(11)
        return False


def hir_custom(value):
    return not ~value


assert hir_custom(Custom()) is False
assert seen[-1] == 10

# The untaken arm must not run, while the taken dynamic arm must still invoke
# its truth protocol. Short-circuiting returns the operand, not a coerced bool.
obj = Custom()
assert (obj or 8) == 8
assert (obj and 8) is obj
assert seen[-2:] == [11, 11]

# An effectful expression whose result is unused must still raise.
class Boom:
    def __invert__(self):
        raise ValueError('invert')


def hir_raises(value):
    ~value; return 1


caught = False
try:
    hir_raises(Boom())
except ValueError:
    caught = True
assert caught
print('HIR optimization: ok')
