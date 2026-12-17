import dis

calls = []


def guarded(x):
    value = 5
    try:
        value = 10 // x
    except ZeroDivisionError:
        return value
    return value


def suspended(x):
    try:
        y = yield x
        yield y + 1
    except ValueError:
        yield 99


def callback(x):
    calls.append(x)
    return x


async def waiting(x):
    return 3 + await x


for fn in (guarded, suspended, callback, waiting):
    assert dis.flow(fn) is None
assert calls == []
assert guarded(0) == 5
assert guarded(5) == 2
g = suspended(7)
assert next(g) == 7
assert g.send(8) == 9
assert g.throw(ValueError()) == 99
assert callback(3) == 3
assert calls == [3]
try:
    dis.flow(42)
    assert False
except TypeError:
    pass
print('HIR flow: ok')
