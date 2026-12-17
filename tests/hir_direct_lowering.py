# Direct SSA emission must preserve evaluation order, local aliases and ABI windows.
def hir_direct_math(a, b):
    z = a + b
    return z * b


def hir_direct_merge(a, b, flag):
    return a + (b if flag else a)


def hir_direct_alias(a, b):
    return a + (a := b)


def hir_direct_loop(n):
    total = 0
    for x in range(n):
        if x == 3:
            continue
        total += x
        if total > 30:
            break
    return total


def hir_direct_call(f, x, y):
    return x + f(x, y)


def hir_direct_keyword(f, x, y):
    return f(x, b=y)


def hir_direct_leaf(a, b):
    return a * b


def hir_direct_short(a, b):
    return a or b


def hir_direct_unpack(values):
    x, y = values
    return x * 100 + y


def hir_direct_aggregate(a, b):
    return [a, b]


def hir_direct_dict(a, b):
    return {a: b}


def hir_direct_method(obj, x):
    return obj.method(x)


def hir_direct_fold():
    return not (1 if True else 0)


def hir_direct_gvn(a):
    return (a + 1000, 1000)


class Probe:
    def __init__(self, value):
        self.value = value

    def method(self, x):
        return self.value + x

    def __bool__(self):
        return self.value != 0


assert hir_direct_math(2, 3) == 15
assert hir_direct_merge(1, 2, True) == 3
assert hir_direct_merge(1, 2, False) == 2
assert hir_direct_alias(7, 9) == 16
assert hir_direct_loop(100) == 33
assert hir_direct_call(hir_direct_leaf, 3, 4) == 15
assert hir_direct_keyword(hir_direct_leaf, 3, 4) == 12
assert hir_direct_short(0, 7) == 7
assert hir_direct_short(4, 7) == 4
assert hir_direct_unpack((3, 4)) == 304
assert hir_direct_unpack([3, 4]) == 304
assert hir_direct_aggregate(1, 2) == [1, 2]
assert hir_direct_dict('a', 2) == {'a': 2}
assert hir_direct_method(Probe(5), 3) == 8
assert hir_direct_short(Probe(0), 7) == 7
assert hir_direct_fold() is False
assert hir_direct_gvn(2) == (1002, 1000)
print('HIR direct lowering: ok')
