# This regression intentionally prints an unraisable exception. The final
# binary's validation captures its output; PGO training streams test output
# and excludes this file to avoid GitHub's Python traceback annotations.
import gc

events = []


class Raising:
    def __del__(self):
        events.append('finalized')
        raise ValueError('expected finalizer error')


def raising():
    obj = Raising()


raising()
try:
    raise KeyError('outer')
except KeyError:
    gc.collect()
    try:
        raise
    except KeyError as exc:
        assert str(exc) == "'outer'"
assert events == ['finalized']
gc.collect()
assert events == ['finalized']


# A dropped generator is closed by the collection that finds it unreachable.
# One that answers GeneratorExit with another value, or whose cleanup raises,
# has nobody to tell: the error is reported and dropped.
def stubborn():
    try:
        yield 1
    except GeneratorExit:
        events.append('refuses')
        yield 2


def failing():
    try:
        yield 1
    finally:
        events.append('cleanup fails')
        raise ValueError('expected cleanup error')


async def astubborn():
    try:
        yield 1
    finally:
        events.append('async refuses')
        yield 2


def drop(make):
    g = make()
    next(g)


def adrop():
    c = astubborn().__anext__()
    try:
        c.send(None)
    except StopIteration as exc:
        events.append(exc.value)


events.clear()
drop(stubborn)
gc.collect()
assert events == ['refuses'], events
drop(failing)
try:
    raise KeyError('outer')
except KeyError:
    gc.collect()
    try:
        raise
    except KeyError as exc:
        assert str(exc) == "'outer'"
assert events == ['refuses', 'cleanup fails'], events
adrop()
gc.collect()
assert events == ['refuses', 'cleanup fails', 1, 'async refuses'], events
gc.collect()
assert len(events) == 4
print('python finalizer errors ok')
