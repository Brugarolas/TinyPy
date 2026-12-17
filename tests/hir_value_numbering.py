# Verify non-speculative value numbering, loop invariants and scalar EA.

def hir_gvn_local(x):
    return (1000, x + 1000)


def hir_gvn_join(flag, x):
    return ((1000 if flag else 1000), x + 1000)


def hir_gvn_conflict(flag, x):
    return ((1000 if flag else 2000), x + 1000)


def hir_gvn_pool(x):
    return (100000, x + 100000)


def hir_gvn_float(x):
    return (1.25, x + 1.25)


def hir_gvn_signed_zero(x):
    return (0.0, x * -0.0)


def hir_licm_loop(n):
    x, y = 0, 0
    for i in range(n):
        x = x + 1000
        y = y + 1000
    return x, y


def hir_licm_float(n):
    x, y = 0.0, 0.0
    for i in range(n):
        x = x + 1.25
        y = y + 1.25
    return x, y


def hir_licm_calls(n, fn):
    x = 0
    for i in range(n):
        x = x + 1000
        fn(x)
        x = x + 1000
    return x


def hir_licm_control(n):
    x, y = 0, 0
    for i in range(n):
        if i == 2:
            continue
        if i == 6:
            break
        x = x + 1000
        y = y + 1000
    return x, y


def hir_licm_nested(n, m):
    x, y = 0, 0
    for i in range(n):
        for j in range(m):
            x = x + 1000
            y = y + 1000
    return x, y


def hir_licm_reentry(n):
    x = 0
    for i in range(n):
        x = x + 1000
        x = x + 1000
    for j in range(n):
        x = x + 2000
        x = x + 2000
    return x


class Adder:
    def __init__(self):
        self.args = []

    def __add__(self, value):
        self.args.append(value)
        return self


def hir_licm_dynamic(obj, n):
    for i in range(n):
        obj = obj + 1000
        obj = obj + 1000
    return obj


class Truth:
    def __init__(self):
        self.calls = 0

    def __bool__(self):
        self.calls += 1
        return self.calls % 2 == 0


def hir_gvn_dynamic(obj):
    return (not obj, not obj)


def hir_ea_single(flag, a, b):
    x, = (a,) if flag else [b]
    return x


assert hir_gvn_local(7) == (1000, 1007)
assert hir_gvn_join(True, 7) == (1000, 1007)
assert hir_gvn_join(False, 7) == (1000, 1007)
assert hir_gvn_conflict(True, 7) == (1000, 1007)
assert hir_gvn_conflict(False, 7) == (2000, 1007)
assert hir_gvn_pool(7) == (100000, 100007)
assert hir_gvn_float(2.0) == (1.25, 3.25)
# Numeric equality alone is insufficient to identify constants.
a, b = hir_gvn_signed_zero(1.0)
assert str(a) != str(b)
for n in (0, 1, 7, 100):
    assert hir_licm_loop(n) == (1000 * n, 1000 * n)
    assert hir_licm_float(n) == (1.25 * n, 1.25 * n)
    seen = []
    assert hir_licm_calls(n, seen.append) == 2000 * n
    assert seen == [2000 * i + 1000 for i in range(n)]
    assert hir_licm_nested(n, 3) == (3000 * n, 3000 * n)
    assert hir_licm_reentry(n) == 6000 * n
assert hir_licm_control(100) == (5000, 5000)
obj = Adder()
assert hir_licm_dynamic(obj, 50) is obj
assert obj.args == [1000] * 100
truth = Truth()
assert hir_gvn_dynamic(truth) == (True, False)
assert truth.calls == 2
p, q = [], []
assert hir_ea_single(True, p, q) is p
assert hir_ea_single(False, p, q) is q
print('HIR value numbering and loop invariant tests: ok')
