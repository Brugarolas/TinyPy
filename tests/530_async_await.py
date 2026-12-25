import gc


def run(awaitable):
    iterator = awaitable.__await__()
    while True:
        try:
            iterator.send(None)
        except StopIteration as exc:
            return exc.value


class Pause:
    def __init__(self, value):
        self.value = value

    def __await__(self):
        sent = yield self.value
        return sent


events = []


async def leaf(value=3):
    events.append(value)
    return value * 2


async def parent():
    x = await leaf(4)
    return x + await leaf(value=5)


coro = parent()
assert events == []
assert run(coro) == 18
assert events == [4, 5]
try:
    run(coro)
    assert False
except RuntimeError:
    pass


async def suspended():
    x = await Pause('first')
    gc.collect()
    y = await Pause('second')
    return x + y


coro = suspended()
assert coro.send(None) == 'first'
assert coro.send(10) == 'second'
try:
    coro.send(20)
    assert False
except StopIteration as exc:
    assert exc.value == 30


async def catches():
    try:
        await Pause('waiting')
    except ValueError as exc:
        return str(exc)


coro = catches()
assert coro.send(None) == 'waiting'
try:
    coro.throw(ValueError('injected'))
    assert False
except StopIteration as exc:
    assert exc.value == 'injected'

# Calling, awaiting, and iterating are distinct protocols.
coro = leaf()
for operation in [lambda: iter(coro), lambda: next(coro), lambda: coro.send(1)]:
    try:
        operation()
        assert False
    except TypeError:
        pass
coro.close()

coro = leaf()
coro.__await__().close()
try:
    coro.send(None)
    assert False
except RuntimeError:
    pass


async def invalid(value):
    return await value


class BadAwait:
    def __await__(self):
        return []


coro = invalid(Pause('partial'))
assert coro.send(None) == 'partial'
try:
    coro.__await__().send(8)
    assert False
except StopIteration as exc:
    assert exc.value == 8

# Two native await expressions cannot own the same suspended coroutine.
child = invalid(Pause('shared'))
first = invalid(child)
second = invalid(child)
assert first.send(None) == 'shared'
try:
    second.send(None)
    assert False
except RuntimeError:
    pass
first.close()


for value in [1, [], BadAwait(), iter([1])]:
    try:
        run(invalid(value))
        assert False
    except TypeError:
        pass

# Protocol lookup uses the type, and field values remain rooted while suspended.
pause = Pause(['kept', 42])
pause.__await__ = lambda: iter([])
coro = invalid(pause)
assert coro.send(None) == ['kept', 42]
gc.collect()
try:
    coro.send({'answer': 7})
    assert False
except StopIteration as exc:
    assert exc.value == {'answer': 7}


async def child_error():
    await Pause('child')
    raise ValueError('child failed')


async def parent_error():
    try:
        await child_error()
    except ValueError as exc:
        return str(exc)


assert run(parent_error()) == 'child failed'


async def bad_stop():
    raise StopIteration('must not become a return')


try:
    run(bad_stop())
    assert False
except RuntimeError:
    pass


def decorate(fn):
    events.append('decorated')
    return fn


@decorate
async def arguments(a, *args, b=2, **kw):
    return a, args, b, kw


assert run(arguments(1, 3, 4, b=5, c=6)) == (1, (3, 4), 5, {'c': 6})


def make_closed(x):
    async def closed(y):
        return x + await leaf(y)
    return closed


assert run(make_closed(10)(4)) == 18


async def precedence():
    return await leaf(2) ** 2, -(await leaf(3)), [await leaf(i) for i in range(3)]


assert run(precedence()) == (16, -6, [0, 2, 4])

# Generator-based __await__ implementations can delegate, send and catch throws.
def delegated():
    result = yield from Pause('delegated').__await__()
    return result + 1


it = delegated()
assert next(it) == 'delegated'
try:
    it.send(9)
    assert False
except StopIteration as exc:
    assert exc.value == 10


class CatchThrow:
    def __await__(self):
        try:
            yield 'catch'
        except ValueError:
            yield 'caught'
        return 12


coro = invalid(CatchThrow())
assert coro.send(None) == 'catch'
assert coro.throw(ValueError) == 'caught'
try:
    coro.send(None)
    assert False
except StopIteration as exc:
    assert exc.value == 12

closed = []


class CloseAware:
    def __await__(self):
        try:
            yield 'close'
        except GeneratorExit:
            closed.append(True)
            raise


coro = invalid(CloseAware())
assert coro.send(None) == 'close'
coro.close()
assert closed == [True]

# Syntax errors must be caught while compiling, including dead branches.
# (Module code itself may await: tests/535_top_level_await.py.)
for source in ['class C:\n    await f()', 'def f():\n    async for x in xs: pass',
               'def f():\n    async with x: pass', 'lambda: await f()',
               'def f():\n    await g()', 'async def f():\n    yield from g()',
               'async def f():\n    yield 1\n    return 2',
               'async def f():\n    def g():\n        await h()',
               'async def f():\n    class C:\n        await h()']:
    try:
        compile(source, '<async-test>', 'exec')
        assert False, source
    except SyntaxError:
        pass

def returned_delegate():
    return (yield from Pause('returned').__await__())


it = returned_delegate()
assert next(it) == 'returned'
try:
    it.send(13)
    assert False
except StopIteration as exc:
    assert exc.value == 13


class Iterator:
    def __iter__(self):
        return self

    def __next__(self):
        return 'external'

    def send(self, value):
        raise StopIteration(value)


class ExternalAwait:
    def __await__(self):
        return Iterator()


coro = invalid(ExternalAwait())
assert coro.send(None) == 'external'
try:
    coro.send(17)
    assert False
except StopIteration as exc:
    assert exc.value == 17


async def reentrant():
    try:
        recursive_coro.send(None)
        assert False
    except (ValueError, RuntimeError):
        return 9


recursive_coro = reentrant()
assert run(recursive_coro) == 9


async def holds(value):
    await Pause(None)
    gc.collect()
    return value[0]


for _ in range(50):
    values = ['rooted']
    coro = holds(values)
    values.append(coro)
    coro.send(None)
    del values
    gc.collect()
    try:
        coro.send(None)
        assert False
    except StopIteration as exc:
        assert exc.value == 'rooted'
del coro
gc.collect()
print('async_await ok')
