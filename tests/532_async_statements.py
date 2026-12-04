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
        return None


class Counter:
    def __init__(self, n):
        self.n = n

    def __aiter__(self):
        return self

    async def __anext__(self):
        await Pause()
        if self.n == 0:
            raise StopAsyncIteration
        self.n -= 1
        return self.n


async def collect(n):
    values = []
    async for value in Counter(n):
        if value == 2:
            continue
        values.append(value)
    else:
        values.append('done')
    return values


assert run(collect(4)) == [3, 1, 0, 'done']
assert run(collect(0)) == ['done']

events = []


class Context:
    def __init__(self, name, suppress=False):
        self.name = name
        self.suppress = suppress

    async def __aenter__(self):
        await Pause()
        events.append(('enter', self.name))
        return self.name

    async def __aexit__(self, kind, value, tb):
        await Pause()
        events.append(('exit', self.name, kind))
        return self.suppress


async def contexts():
    async with Context('a') as a, Context('b') as b:
        assert (a, b) == ('a', 'b')
        return 42


assert run(contexts()) == 42
assert events == [('enter', 'a'), ('enter', 'b'), ('exit', 'b', None), ('exit', 'a', None)]
events.clear()


async def suppress():
    async with Context('s', True):
        raise ValueError('handled')
    return 7


assert run(suppress()) == 7
assert events == [('enter', 's'), ('exit', 's', ValueError)]
events.clear()


async def exits():
    async for value in Counter(4):
        async with Context(str(value)):
            if value == 3:
                continue
            if value == 1:
                break
    else:
        assert False
    return value


assert run(exits()) == 1
assert events == [('enter', '3'), ('exit', '3', None), ('enter', '2'),
                  ('exit', '2', None), ('enter', '1'), ('exit', '1', None)]
events.clear()


async def returns_from_loop():
    async with Context('outer'):
        async for value in Counter(3):
            async with Context('inner'):
                for j in range(2):
                    return value + j


assert run(returns_from_loop()) == 2
assert events == [('enter', 'outer'), ('enter', 'inner'),
                  ('exit', 'inner', None), ('exit', 'outer', None)]
events.clear()


async def propagates():
    try:
        async with Context('outer'), Context('inner'):
            await Pause()
            raise KeyError('boom')
    except KeyError:
        return 'handled outside'


assert run(propagates()) == 'handled outside'
assert events == [('enter', 'outer'), ('enter', 'inner'),
                  ('exit', 'inner', KeyError), ('exit', 'outer', KeyError)]
events.clear()


class FailedEnter(Context):
    async def __aenter__(self):
        await Pause()
        raise ValueError('enter failed')


async def enter_failure():
    async with Context('outer'), FailedEnter('inner'):
        assert False


try:
    run(enter_failure())
    assert False
except ValueError:
    pass
assert events == [('enter', 'outer'), ('exit', 'outer', ValueError)]
events.clear()


class OneItem(Context):
    async def __aenter__(self):
        await Pause()
        events.append(('enter', self.name))
        return (1,)


async def bad_target():
    async with OneItem('a') as (x, y):
        assert False


try:
    run(bad_target())
    assert False
except ValueError:
    pass
assert events == [('enter', 'a'), ('exit', 'a', ValueError)]
events.clear()


async def parenthesized():
    async with (
        Context('a') as a,
        Context('b') as b,
    ):
        assert (a, b) == ('a', 'b')
    async with (Context('c')) as c:
        assert c == 'c'
    async with (Context('d')):
        return


assert run(parenthesized()) is None
assert events == [('enter', 'a'), ('enter', 'b'), ('exit', 'b', None),
                  ('exit', 'a', None), ('enter', 'c'), ('exit', 'c', None),
                  ('enter', 'd'), ('exit', 'd', None)]

# Resolve __aexit__ before entering; rebinding it inside the body has no effect.
original_exit = Context.__aexit__


async def wrong_exit(self, kind, value, tb):
    assert False


async def rebind_exit():
    async with Context('cached'):
        Context.__aexit__ = wrong_exit


run(rebind_exit())
Context.__aexit__ = original_exit
assert events[-1] == ('exit', 'cached', None)


class BadIterator:
    def __aiter__(self):
        return self

    def __anext__(self):
        return 3


async def invalid_iter(value):
    async for x in value:
        pass


for value in [[], BadIterator()]:
    try:
        run(invalid_iter(value))
        assert False
    except TypeError:
        pass

# StopAsyncIteration raised by the body must not terminate the loop normally.
async def body_stop():
    async for value in Counter(2):
        raise StopAsyncIteration('body')


try:
    run(body_stop())
    assert False
except StopAsyncIteration:
    pass
print('async_statements ok')
