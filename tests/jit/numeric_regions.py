# Numeric regions span branches and loops: values stay in machine registers
# across blocks and iterations, and register writes are deferred until an
# exit. Every exit (guard, overflow, poll, branch out of the region) must show
# the interpreter exactly the unoptimized state.


def sum_squares(n):
    total = 0
    for i in range(n):
        total += i * i
    return total


def closed_squares(n):
    return (n - 1) * n * (2 * n - 1) // 6


for n in [0, 1, 2, 17, 5000, 20000]:   # > 4096 iterations: the fuel poll exits
    assert sum_squares(n) == closed_squares(n)


# Locals written in the loop are visible after it (exit writes).
def last_values(n):
    a = -1
    b = -1
    i = -1
    for i in range(n):
        a = i * 2
        b = a + 1
    return a, b, i


assert last_values(0) == (-1, -1, -1)
assert last_values(10) == (18, 19, 9)
assert last_values(9000) == (17998, 17999, 8999)


# While loops are headed by their compare-branch.
def while_sum(n, step):
    i = 0
    acc = 0
    while i < n:
        acc = acc + i * step
        i = i + 1
    return acc, i


assert while_sum(100, 3) == (3 * 4950, 100)
assert while_sum(10000, 2) == (2 * 49995000, 10000)
assert while_sum(0, 2) == (0, 0)


# Branches inside the loop: phis at joins, bool flags across blocks.
def branchy(n, k):
    hits = 0
    small = 0
    acc = 0
    for i in range(n):
        flag = i < k
        if flag:
            small += 1
        elif i % 3 == 0:
            hits += 2
        else:
            acc = acc - i
    return hits, small, acc


def branchy_reference(n, k):
    hits = sum([2 for i in range(n) if i >= k and i % 3 == 0])
    small = len([i for i in range(n) if i < k])
    acc = -sum([i for i in range(n) if i >= k and i % 3 != 0])
    return hits, small, acc


for n, k in [(10, 3), (1000, 250), (9000, 4000)]:
    assert branchy(n, k) == branchy_reference(n, k)


# continue / break leave and re-enter blocks of the region.
def skip_and_stop(n, stop):
    acc = 0
    for i in range(n):
        if i % 3 == 0:
            continue
        if i > stop:
            break
        acc += i
    return acc


assert skip_and_stop(100, 50) == sum([i for i in range(51) if i % 3 != 0])
assert skip_and_stop(10000, 9000) == sum([i for i in range(9001) if i % 3 != 0])


# Floats carried around the loop, compared against ints and constants.
def reflect(n, step):
    x = 0.0
    hits = 0
    for i in range(n):
        x += step
        if x >= 10:
            step = -0.5
            hits += 1
        elif x <= 0:
            step = 0.5
            hits += 1
    return hits, x


assert reflect(1000, 0.5) == (50, 0.0)
assert reflect(41, 0.5) == (2, 0.5)


# An int register read by float operations (F64 view of the loop variable).
def ramp(n):
    f = 0.0
    for i in range(n):
        f = f + i * 0.5
    return f


assert ramp(1000) == 0.5 * 499500


# A float accumulator that starts as an int: the preheader check fails once,
# the interpreter runs an iteration, then the loop re-enters natively.
def half_steps(n):
    x = 0
    for i in range(n):
        x += 0.5
    return x


assert half_steps(0) == 0 and type(half_steps(0)) is int
assert half_steps(6000) == 3000.0


# A type change in the middle of the loop leaves the region with its state.
def becomes_float(n, k):
    total = 0
    for i in range(n):
        total += i
        if i == k:
            total = total + 0.5
    return total


assert becomes_float(100, 50) == 4950.5
assert becomes_float(9000, 6000) == 9000 * 8999 // 2 + 0.5


# Overflow mid-loop: the interpreter resumes at the multiplication with the
# deferred values and computes the wrapped (or big) product itself.
def powers(n, base):
    x = 1
    count = 0
    for i in range(n):
        x = x * base
        count += 1
    return x, count


def powers_reference(n, base):
    x = 1
    count = 0
    values = [base]
    for i in range(n):
        x = x * values[0]     # a subscript keeps this loop out of regions
        count += 1
    return x, count


assert powers(30, 3) == powers_reference(30, 3)
assert powers(100, 3) == powers_reference(100, 3)


# Division by zero in the middle of a loop raises at the right iteration.
def divide_down(n, k):
    acc = 0
    for i in range(n):
        acc += 100 // (k - i)
    return acc


assert divide_down(10, 20) == sum([100 // (20 - i) for i in range(10)])
try:
    divide_down(30, 20)
    assert False
except ZeroDivisionError:
    pass


# NaN comparisons keep their unordered semantics inside regions.
def count_nan(values):
    lt = 0
    ge = 0
    ne = 0
    for v in values:
        x = v * 1.0
        if x < 1.0:
            lt += 1
        if not (x < 1.0):
            ge += 1
        if x != x:
            ne += 1
    return lt, ge, ne


nan = float('nan')
assert count_nan([0.5, nan, 2.0, nan, -1.0] * 20) == (40, 60, 40)


# Nested loops: the inner loop is its own region, the outer one stays native.
def grid(n, m):
    acc = 0
    for i in range(n):
        j = 0
        while j < m:
            acc += i * j
            j += 1
    return acc


assert grid(30, 40) == sum([i for i in range(30)]) * sum([j for j in range(40)])


# Assigning the loop variable inside the body.
def reassign(n):
    acc = 0
    for i in range(n):
        i = i * 2
        acc += i
    return acc, i


assert reassign(100) == (9900, 198)


# Exits to code that reads values computed in the region.
def then_call(n):
    acc = 0
    for i in range(n):
        acc += i
    return str(acc) + ':' + str(n)


assert then_call(5000) == '12497500:5000'
