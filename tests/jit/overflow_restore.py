# A checked add or subtract in a native loop may write its result over its
# first operand's register (JIT_LIR_FLAG_RESTORABLE): when it overflows, the
# exit must give the interpreter the operand back exactly, and the loop goes
# on from there. TinyPy's ints wrap at 64 bits, CPython's grow: either
# result is accepted, never an off-by-one or a lost value.

MAX = 9223372036854775807
MIN = -9223372036854775807 - 1


def count_up(start, n):
    c = start
    for i in range(n):
        if i % 3 != 2:
            c += 1
    return c


def count_down(start, n):
    c = start
    for i in range(n):
        c -= 2
    return c


def step_sum(start, step, n):
    total = start
    for i in range(n):
        total = total + step
    return total


def wrap(v):
    while v > MAX:
        v -= 2 * (MAX + 1)
    while v < MIN:
        v += 2 * (MAX + 1)
    return v


for _ in range(30):
    for start, n in ((0, 100), (MAX - 20, 60), (MAX - 1, 9)):
        exact = start + len([i for i in range(n) if i % 3 != 2])
        assert count_up(start, n) in (exact, wrap(exact)), (start, n)
    for start, n in ((0, 50), (MIN + 30, 40)):
        exact = start - 2 * n
        assert count_down(start, n) in (exact, wrap(exact))
    exact = MAX - 1000 + 7 * 400
    assert step_sum(MAX - 1000, 7, 400) in (exact, wrap(exact))
