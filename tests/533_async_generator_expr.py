import gc


class Pause:
    def __await__(self):
        yield 'pause'
        return None


class AsyncRange:
    def __init__(self, count, log):
        self.count = count
        self.log = log
        self.i = 0

    def __aiter__(self):
        self.log.append('aiter')
        return self

    async def __anext__(self):
        self.log.append('anext')
        await Pause()
        if self.i >= self.count:
            raise StopAsyncIteration
        value = self.i
        self.i += 1
        return value


def drive(awaitable):
    iterator = awaitable.__await__()
    while True:
        try:
            next(iterator)
        except StopIteration as exc:
            return exc.value


async def collect(values):
    result = []
    async for value in values:
        result.append(value)
    return result


log = []
g = (value * 2 async for value in AsyncRange(3, log) if value != 1)
assert log == ['aiter']
assert drive(g.__anext__()) == 0
gc.collect()
assert drive(collect(g)) == [4]
assert log == ['aiter', 'anext', 'anext', 'anext', 'anext']


def delayed():
    log = []
    factor = 2
    result = (factor * x async for x in AsyncRange(3, log))
    assert log == ['aiter']
    factor = 5
    return result


g = delayed()
gc.collect()
assert drive(collect(g)) == [0, 5, 10]
log = []
g = ((x, y) for x in range(3) async for y in AsyncRange(x, log))
assert log == []
assert drive(collect(g)) == [(1, 0), (2, 0), (2, 1)]


async def transformed(value):
    await Pause()
    return value * 2


async def positive(value):
    await Pause()
    return value > 0


# Await in the deferred body makes an asynchronous expression even outside
# an async function. The outer iterable still uses its enclosing scope.
g = (await transformed(x) for x in range(3))
assert drive(collect(g)) == [0, 2, 4]


async def creator():
    factor = 2
    result = (factor * await transformed(x) for x in range(3) if await positive(x))
    factor = 3
    return result


g = drive(creator())
gc.collect()
assert drive(collect(g)) == [6, 12]

# Async iteration errors happen while consuming, after eager __aiter__.
g = (1 / x async for x in AsyncRange(2, []))
try:
    drive(g.__anext__())
    assert False
except ZeroDivisionError:
    pass
try:
    drive(g.__anext__())
    assert False
except StopAsyncIteration:
    pass

log = []
g = (x async for x in AsyncRange(10, log))
assert drive(g.__anext__()) == 0
drive(g.aclose())
try:
    drive(g.__anext__())
    assert False
except StopAsyncIteration:
    pass

print('async generator expressions: ok')
