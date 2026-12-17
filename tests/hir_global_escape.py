# Cross-block scalar replacement must preserve aliases, evaluation order,
# observable local bindings, escape paths and exceptions in both execution tiers.

def hir_ea_diamond(flag, a, b, c, d):
    x, y = (a, b) if flag else [c, d]
    return x, y


def hir_ea_nested(flag, other, a, b, c):
    x, y = (a, b) if flag else ((b, c) if other else [c, a])
    return x, y


def hir_ea_repeated(flag, n):
    x, y = 0, 1
    for i in range(n):
        x, y = (y, x) if flag else [x, y]
        flag = not flag
    return x, y


def hir_ea_two_families(flag, a, b, c):
    x, y = (a, b) if flag else [b, a]
    p, q, r = (x, y, c) if flag else [c, y, x]
    return p, q, r


def hir_ea_escape(flag, a, b):
    return (a, b) if flag else [b, a]


def hir_ea_local_escape(flag, a, b):
    obj = (a, b) if flag else [b, a]
    x, y = obj
    return obj, x, y


def hir_ea_mixed_width(flag):
    x, y = (1, 2) if flag else [3, 4, 5]
    return x, y


def hir_ea_mixed_object(flag, obj):
    x, y = (1, 2) if flag else obj
    return x, y


def hir_ea_aliased_inputs(flag, a, b):
    a, b = (b, a) if flag else [a, b]
    return a, b


seen = []


def record(value):
    seen.append(value)
    return value


def hir_ea_effect_order(flag):
    a, b = (record(1), record(2)) if flag else [record(3), record(4)]
    return a, b


def hir_local_truth():
    x = 1; return not x


def hir_local_false():
    x = False; return not x


def hir_local_call():
    x = 1; record(x); return not x


def hir_local_line():
    x = 1
    return not x


def hir_local_branch():
    x = 1; return 10 if x else 20


class Token:
    pass


class Iterable:
    def __iter__(self):
        seen.append(5)
        return iter((6, 7))


a, b, c, d = Token(), Token(), Token(), Token()
for i in range(50):
    x, y = hir_ea_diamond(True, a, b, c, d)
    assert x is a and y is b
    x, y = hir_ea_diamond(False, a, b, c, d)
    assert x is c and y is d
    assert hir_ea_nested(True, False, 1, 2, 3) == (1, 2)
    assert hir_ea_nested(False, True, 1, 2, 3) == (2, 3)
    assert hir_ea_nested(False, False, 1, 2, 3) == (3, 1)
    assert hir_ea_repeated(True, 5) == (1, 0)
    assert hir_ea_repeated(False, 5) == (0, 1)
    assert hir_ea_two_families(True, 1, 2, 3) == (1, 2, 3)
    assert hir_ea_two_families(False, 1, 2, 3) == (3, 1, 2)
    assert type(hir_ea_escape(True, a, b)) is tuple
    assert type(hir_ea_escape(False, a, b)) is list
    obj, x, y = hir_ea_local_escape(False, a, b)
    assert type(obj) is list and obj[0] is x and obj[1] is y
    assert hir_ea_mixed_width(True) == (1, 2)
    assert hir_ea_mixed_object(True, None) == (1, 2)
    assert hir_ea_aliased_inputs(True, a, b) == (b, a)
    assert hir_ea_aliased_inputs(False, a, b) == (a, b)
    assert hir_ea_effect_order(True) == (1, 2)
    assert hir_ea_effect_order(False) == (3, 4)
    assert hir_local_truth() is False
    assert hir_local_false() is True
    assert hir_local_call() is False
    assert hir_local_line() is False
    assert hir_local_branch() == 10
assert seen == [1, 2, 3, 4, 1] * 50
assert hir_ea_mixed_object(False, Iterable()) == (6, 7)
assert seen[-1] == 5
caught = False
try:
    hir_ea_mixed_width(False)
except ValueError:
    caught = True
assert caught
print('HIR global escape and local versions: ok')
