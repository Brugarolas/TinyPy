# Direct SSA regression cases: edge-dependent values, observable names,
# scalar families, and special control. Run with both execution tiers.
state = 0
seen = []


def hir_direct_global(x):
    global state
    state = x; y = state
    state += 1
    return y, state


def hir_direct_delete():
    global state
    del state


def hir_direct_chain(a, b, c):
    return a < b < c


def hir_direct_chain_prefix(prefix, a, b, c):
    return prefix, a < b < c


def hir_direct_star(values):
    a, *middle, b = values
    return a, middle, b


def hir_direct_varargs(fn, args, kwargs):
    return fn(*args, **kwargs)


def leaf(a, b=2):
    return a + b


def hir_direct_pattern(subject):
    match subject:
        case [a, b]:
            return a + b
        case _:
            return -1


def hir_direct_import():
    import math
    return math.sqrt(81)


def hir_direct_regional(a, b, c):
    a, b = [b, a]
    return a, b, c


def hir_direct_virtual(flag, a, b, c):
    a, b = (b, a) if flag else [a, c]
    return a, b


def hir_direct_hoist(n):
    a, b = 0, 0
    for i in range(n):
        a += 1000
        b += 1000
    return a, b


def hir_direct_handler(n):
    total = 0
    for i in range(n):
        try:
            try:
                if i == 2:
                    raise ValueError('inner')
                total += i
            except ValueError:
                total += 10
                raise KeyError('outer')
        except KeyError:
            total += 100
    return total


def hir_direct_suspend(a):
    try:
        value = a + (yield 3)
        yield value
    except ValueError:
        yield -1


class Manager:
    def __enter__(self):
        seen.append('enter')
        return 2

    def __exit__(self, *args):
        seen.append('exit')


def hir_direct_with():
    with Manager() as value:
        result = value + 1
    return result


class Pause:
    def __await__(self):
        yield 'pause'
        return 4


class AsyncManager:
    async def __aenter__(self):
        seen.append('async enter')
        return await Pause()

    async def __aexit__(self, kind, value, tb):
        await Pause()
        seen.append('async exit')
        return False


async def hir_direct_async(a):
    async with AsyncManager() as value:
        return a + value + await Pause()


def run(awaitable):
    iterator = awaitable.__await__()
    while True:
        try:
            iterator.send(None)
        except StopIteration as exc:
            return exc.value


class Holder:
    if True:
        value = 5
    else:
        value = -1
    try:
        raise ValueError('class')
    except ValueError:
        extra = value + 2


assert Holder.value == 5 and Holder.extra == 7
for i in range(20):
    assert hir_direct_global(i) == (i, i + 1)
    assert hir_direct_chain(1, 2, 3) is True
    assert hir_direct_chain(3, 2, 1) is False
    assert hir_direct_chain_prefix(i, 1, 2, 3) == (i, True)
    assert hir_direct_chain_prefix(i, 1, 3, 2) == (i, False)
    assert hir_direct_star([1, 2, 3, 4]) == (1, [2, 3], 4)
    assert hir_direct_varargs(leaf, [3], {'b': 4}) == 7
    assert hir_direct_pattern([2, 3]) == 5
    assert hir_direct_pattern([2]) == -1
    assert hir_direct_regional(1, 2, 3) == (2, 1, 3)
    assert hir_direct_virtual(True, 1, 2, 3) == (2, 1)
    assert hir_direct_virtual(False, 1, 2, 3) == (1, 3)
    assert hir_direct_hoist(i) == (1000 * i, 1000 * i)
    assert hir_direct_handler(5) == 118
assert hir_direct_import() == 9
hir_direct_delete()
assert 'state' not in globals()
g = hir_direct_suspend(7)
assert next(g) == 3
assert g.send(8) == 15
assert g.throw(ValueError('test')) == -1
assert hir_direct_with() == 3
assert run(hir_direct_async(5)) == 13
# TinyPy's synchronous with helper historically invokes __exit__ without
# CPython's exception triple; the test does not rely on that distinction.
assert seen == ['enter', 'exit', 'async enter', 'async exit']
print('HIR direct extended: ok')
