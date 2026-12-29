"""An inner loop that reads what its outer loop set (the outer variable, a list
and its length): a region reads them once on the way into the inner loop
(jit_opt_licm: every back edge of the loop, frame-register guards) unless the
inner loop can change them. Each function is called the first time with a
large size, so the region is entered half way through (a side entry at the
inner loop's header), then again normally."""
import gc

TINYPY = hasattr(gc, 'setup_debug_callback')


def reference_sum(x, n):
    total = 0.0
    i = 1
    while i <= n:
        a = 0.0
        j = 1
        while j <= n:
            ij = i + j - 1
            a = a + x[j] * (1.0 / (ij * (ij - 1) * 0.5 + i))
            j += 1
        total += a * i
        i += 1
    return total


def nested_sum(x, n):
    total = 0.0
    for i in range(1, n + 1):
        a = 0.0
        for j in range(1, n + 1):
            ij = i + j - 1
            a = a + x[j] * (1.0 / (ij * (ij - 1) * 0.5 + i))
        total += a * i
    return total


for n in [300, 5, 1, 0, 40]:
    x = [1.0 + k * 0.25 for k in range(n + 1)]
    assert nested_sum(x, n) == reference_sum(x, n), n


# Two ways back to the inner loop's header (a `continue`).
def with_continue(x, n):
    total = 0
    for i in range(n):
        for j in range(n):
            if (i + j) % 3 == 0:
                continue
            total += x[j] * i
    return total


def with_continue_ref(x, n):
    total = 0
    for i in range(n):
        for j in range(n):
            if (i + j) % 3 != 0:
                total += x[j] * i
    return total


for n in [400, 7, 0]:
    x = list(range(n))
    assert with_continue(x, n) == with_continue_ref(x, n), n


# The outer variable changes type from one entry of the inner loop to the next.
def mixed(values, n):
    out = []
    for v in values:
        s = 0
        for j in range(n):
            s = s + v * j
        out.append(s)
    return out


vals = [1, 2.5, 3, -1.25, 7, 0.5] * 40
assert mixed(vals, 200) == [v * (199 * 200 // 2) for v in vals]


# An inner loop that runs no trip, where the outer variable is not a number:
# reading it on the way into the loop must not change what happens.
def zero_trip(items):
    out = []
    for v in items:
        n = 0 if v is None or isinstance(v, str) else 50
        s = 0
        for j in range(n):
            s = s + v + j
        out.append(s)
    return out


items = [3, 'text', 4.5, None, 2] * 50
expect = [0 if v is None or isinstance(v, str) else 50 * v + 1225 for v in items]
assert zero_trip(items) == expect


# The inner loop rebinds the outer variable: read on every trip.
def rebinds(n):
    out = []
    for i in range(n):
        s = 0
        for j in range(n):
            s += i
            if j == n // 2:
                i = i + 1000
        out.append(s)
    return out


def rebinds_ref(n):
    out = []
    for i in range(n):
        half = n // 2
        out.append(i * (half + 1) + (i + 1000) * (n - half - 1))
    return out


for n in [300, 9, 1]:
    assert rebinds(n) == rebinds_ref(n), n


# The list grows and is replaced inside the inner loop: its data and length
# read on every trip.
def grows(n):
    x = [1, 2, 3]
    total = 0
    for i in range(n):
        for j in range(len(x)):
            total += x[j] + i
            if j == 1 and len(x) < 200:
                x.append(j + i)
            if j == 150:
                x = x[:10]
    return total, len(x)


def grows_ref(n):
    x = [1, 2, 3]
    total = 0
    i = 0
    while i < n:
        limit = len(x)
        j = 0
        while j < limit:
            total += x[j] + i
            if j == 1 and len(x) < 200:
                x.append(j + i)
            if j == 150:
                x = x[:10]
            j += 1
        i += 1
    return total, len(x)


for n in [300, 4]:
    assert grows(n) == grows_ref(n), n


# exec inside the inner loop (a call: the outer variable is read again after
# it; exec writes a copy of the locals, the variable keeps its value).
def rebound_by_exec(n):
    out = []
    for i in range(n):
        s = 0
        for j in range(4):
            s += i
            if j == 1 and i == 2:
                exec('i = 100')
        out.append(s)
    return out


assert rebound_by_exec(5) == [0, 4, 8, 12, 16]


# An attribute written on the way to one back edge (a `continue`) and read on
# the way to the other: the loop is every path back to its header.
class Box:
    pass


def field_continue(n, write_on_continue):
    o = Box()
    o.v = 0
    s = 0
    for i in range(3):
        for j in range(n):
            if j % 7 == 3:
                if write_on_continue:
                    o.v = o.v + 1
                else:
                    s += o.v
                continue
            if write_on_continue:
                s += o.v
            else:
                o.v = o.v + 2
    return s, o.v


def field_continue_ref(n, write_on_continue):
    v = 0
    s = 0
    for i in range(3):
        j = 0
        while j < n:
            if j % 7 == 3:
                if write_on_continue:
                    v += 1
                else:
                    s += v
            elif write_on_continue:
                s += v
            else:
                v += 2
            j += 1
    return s, v


for n in [400, 10, 0]:
    for w in [True, False]:
        assert field_continue(n, w) == field_continue_ref(n, w), (n, w)

print('ok')
