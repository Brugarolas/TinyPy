import gc


class Pause:
    def __init__(self, value):
        self.value = value

    def __await__(self):
        yield self.value
        return None


async def guarded(log, failing):
    try:
        if failing:
            raise ValueError('pending')
        return [7]
    finally:
        log.append('begin')
        await Pause('cleanup')
        gc.collect()
        log.append('end')


for failing in (False, True):
    log = []
    coro = guarded(log, failing)
    assert coro.send(None) == 'cleanup'
    assert log == ['begin']
    gc.collect()
    try:
        coro.send(None)
        assert False
    except StopIteration as exc:
        assert not failing and exc.value == [7]
    except ValueError as exc:
        assert failing and str(exc) == 'pending'
    assert log == ['begin', 'end']

# Throwing into cleanup replaces either the saved exception or the return.
for failing in (False, True):
    log = []
    coro = guarded(log, failing)
    assert coro.send(None) == 'cleanup'
    try:
        coro.throw(KeyError('replacement'))
        assert False
    except KeyError:
        pass
    assert log == ['begin']


class Manager:
    def __init__(self, log):
        self.log = log

    async def __aenter__(self):
        self.log.append('enter')
        return self

    async def __aexit__(self, kind, value, tb):
        self.log.append('exit-begin')
        await Pause('exit')
        gc.collect()
        self.log.append('exit-end')
        return False


async def finally_inside_with(log):
    async with Manager(log):
        try:
            return [42]
        finally:
            log.append('finally-begin')
            await Pause('finally')
            log.append('finally-end')


async def with_inside_finally(log):
    try:
        return [42]
    finally:
        async with Manager(log):
            await Pause('finally')


for fn, first, expected in (
    (finally_inside_with, 'finally',
     ['enter', 'finally-begin', 'finally-end', 'exit-begin', 'exit-end']),
    (with_inside_finally, 'finally', ['enter', 'exit-begin', 'exit-end']),
):
    log = []
    coro = fn(log)
    assert coro.send(None) == first
    gc.collect()
    assert coro.send(None) == 'exit'
    gc.collect()
    try:
        coro.send(None)
        assert False
    except StopIteration as exc:
        assert exc.value == [42]
    assert log == expected


async def loop_cleanup(log):
    for i in range(3):
        try:
            if i == 0:
                continue
            break
        finally:
            await Pause(i)
            log.append(i)
    else:
        log.append('wrong')
    return 'done'


log = []
coro = loop_cleanup(log)
assert coro.send(None) == 0
assert coro.send(None) == 1
try:
    coro.send(None)
    assert False
except StopIteration as exc:
    assert exc.value == 'done'
assert log == [0, 1]

print('async finally: ok')
