def run(awaitable):
    iterator = awaitable.__await__()
    while True:
        try:
            iterator.send(None)
        except StopIteration as exc:
            return exc.value


class Pause:
    def __await__(self):
        yield 'pause'


async def numbers(n):
    for i in range(n):
        await Pause()
        yield i


async def collect():
    values = []
    async for x in numbers(5):
        values.append(x)
    return values


assert run(collect()) == [0, 1, 2, 3, 4]


async def receive():
    value = yield 1
    yield value * 2


gen = receive()
assert run(gen.__anext__()) == 1
assert run(gen.asend(3)) == 6
assert run(gen.aclose()) is None
try:
    run(gen.__anext__())
    assert False
except StopAsyncIteration:
    pass
async def caught():
    try:
        yield 1
    except ValueError:
        await Pause()
        yield 2


gen = caught()
assert run(gen.__anext__()) == 1
assert run(gen.athrow(ValueError('injected'))) == 2
run(gen.aclose())

events = []


class Context:
    async def __aenter__(self):
        events.append('enter')

    async def __aexit__(self, kind, value, tb):
        await Pause()
        events.append(kind)


async def managed():
    async with Context():
        yield 1


gen = managed()
assert run(gen.__anext__()) == 1
assert run(gen.aclose()) is None
assert events == ['enter', GeneratorExit]

# One pending asend owns the generator until its await operation finishes.
gen = numbers(2)
first = gen.__anext__()
assert first.send(None) == 'pause'
try:
    run(gen.__anext__())
    assert False
except RuntimeError:
    pass
try:
    first.send(None)
    assert False
except StopIteration as exc:
    assert exc.value == 0
assert run(gen.__anext__()) == 1
run(gen.aclose())


async def bad_stop():
    yield 1
    raise StopAsyncIteration('bad')


gen = bad_stop()
assert run(gen.__anext__()) == 1
try:
    run(gen.__anext__())
    assert False
except RuntimeError:
    pass
print('async_generators ok')
