# Inspection must not execute a function or mutate its active register code.
import dis

hir_inspect_events = []


def hir_inspect_branch(flag, x, y):
    return (x + 1 if flag else y + 2) * 3


def hir_inspect_loop(n):
    total = 0
    for i in range(n):
        total += i
    return total


def hir_inspect_effect(x):
    hir_inspect_events.append(x)
    return x


def hir_inspect_handler(x):
    try:
        return 10 // x
    except ZeroDivisionError:
        return 17


def hir_inspect_generator(x):
    y = yield x
    yield y + 1


for fn in (hir_inspect_branch, hir_inspect_loop, hir_inspect_effect,
           hir_inspect_handler, hir_inspect_generator):
    assert dis.hir(fn) is None
    assert dis.reg(fn) is None
assert hir_inspect_events == []
assert dis.dis(hir_inspect_branch) is None
assert hir_inspect_branch(True, 2, 8) == 9
assert hir_inspect_branch(False, 2, 8) == 30
assert hir_inspect_loop(10) == 45
assert hir_inspect_handler(0) == 17
assert hir_inspect_handler(2) == 5
g = hir_inspect_generator(3)
assert next(g) == 3
assert g.send(8) == 9
assert hir_inspect_effect(4) == 4
assert hir_inspect_events == [4]
assert dis.reg(hir_inspect_effect) is None
assert hir_inspect_effect(5) == 5
assert hir_inspect_events == [4, 5]
code = compile('1 + 2', '<hir-inspect>', 'eval')
assert dis.hir(code) is None
assert dis.reg(code) is None
assert eval(code) == 3
for inspect in (dis.dis, dis.hir, dis.reg):
    try:
        inspect(1)
        assert False
    except TypeError:
        pass
print('HIR inspection: ok')
