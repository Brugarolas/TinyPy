# Source-HIR purity summaries must preserve runtime dependency guards.
HIR_MEMO_OFFSET = 3


def hir_memo_helper(x):
    return x + HIR_MEMO_OFFSET + HIR_MEMO_OFFSET


def hir_memo_linear(x):
    return hir_memo_helper(x)


def hir_memo_loop(x):
    """The docstring must not prevent memoization."""
    total = 0
    for i in range(2):
        total += hir_memo_helper(x)
    return total


def hir_memo_fib(n):
    if n < 2:
        return n
    return hir_memo_fib(n - 1) + hir_memo_fib(n - 2)


assert hir_memo_fib(20) == 6765
assert hir_memo_fib(20) == 6765
assert hir_memo_linear(4) == 10
assert hir_memo_linear(4) == 10
assert hir_memo_loop(4) == 20
assert hir_memo_loop(4) == 20
HIR_MEMO_OFFSET = 5
assert hir_memo_linear(4) == 14
assert hir_memo_linear(4) == 14
assert hir_memo_loop(4) == 28
assert hir_memo_loop(4) == 28

# Replacement of a pure transitive dependency must invalidate old hits.
def hir_memo_helper(x):
    return x * 3


assert hir_memo_linear(4) == 12
assert hir_memo_loop(4) == 24

# Side effects from an impure replacement must never be skipped.
hir_memo_events = []


def hir_memo_helper(x):
    hir_memo_events.append(x)
    return x


assert hir_memo_linear(4) == 4
assert hir_memo_linear(4) == 4
assert hir_memo_loop(4) == 8
assert hir_memo_loop(4) == 8
assert hir_memo_events == [4, 4, 4, 4, 4, 4]

# More than four unique names use the out-of-line dependency summary.
HIR_G1, HIR_G2, HIR_G3, HIR_G4, HIR_G5 = 1, 2, 3, 4, 5


def hir_memo_many(x):
    for i in range(1):
        pass
    return x + HIR_G1 + HIR_G2 + HIR_G3 + HIR_G4 + HIR_G5


assert hir_memo_many(1) == 16
assert hir_memo_many(1) == 16
HIR_G5 = 10
assert hir_memo_many(1) == 21
assert hir_memo_many(1) == 21

# Ensure a failed nested parser context does not poison subsequent compilations.
for i in range(10):
    try:
        compile('def outer():\n    def inner():\n        return (\n', '<bad-hir>', 'exec')
        assert False
    except SyntaxError:
        pass
assert eval(compile('lambda x: x + 1', '<good-hir>', 'eval'))(3) == 4
print('HIR parser and memoization: ok')
