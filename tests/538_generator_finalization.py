"""Generators, coroutines and async generators that are dropped while suspended inside `try` or `with`: closing them
runs what is pending. The reference implementation does it when the last reference goes away; a tracing collector when
a collection finds them unreachable, so every check follows a collection."""
import gc


_ = None


def collect(*over):
    """A collection that finds dropped generators unreachable. A frame's dead registers are roots like the live
    ones, and a callee that was laid over them may have left a generator there: the arguments of this call are
    written over those registers first (callers pass sixteen)."""
    gc.collect()
    gc.collect()


def run(awaitable):
    iterator = awaitable.__await__()
    out = []
    while True:
        try:
            out.append(iterator.send(None))
        except StopIteration as exc:
            return exc.value, out


class Pause:
    def __init__(self, tag):
        self.tag = tag

    def __await__(self):
        got = yield self.tag
        return got


class Guard:
    def __init__(self, log, tag):
        self.log = log
        self.tag = tag

    def __enter__(self):
        self.log.append('enter ' + self.tag)
        return self

    def __exit__(self, kind, value, trace):
        self.log.append('exit %s %s' % (self.tag, kind.__name__ if kind else None))
        return False


def counting(log, n):
    try:
        for i in range(n):
            yield i
    finally:
        log.append('finally')


def started(make, steps):
    g = make()
    return [next(g) for _ in range(steps)]


def plain_finally():
    log = []
    got = started(lambda: counting(log, 5), 2)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    first = list(log)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, first, log


def never_started_or_done():
    log = []

    def drop():
        a = counting(log, 3)            # never started: nothing pending
        b = counting(log, 3)
        c = counting(log, 3)
        done = list(b)                  # ran to the end: its finally ran then
        next(c)
        c.close()                       # closed: likewise
        return done

    done = drop()
    before = list(log)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return done, before, log


def nested(log):
    try:
        try:
            with Guard(log, 'g'):
                yield 1
                yield 2
        finally:
            log.append('inner')
    finally:
        log.append('outer')


def nested_order():
    log = []
    got = started(lambda: nested(log), 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, log


def catching(log):
    try:
        yield 1
    except GeneratorExit:
        log.append('caught exit')
        raise
    except BaseException as exc:
        log.append('caught %s' % type(exc).__name__)
    else:
        log.append('else')
    finally:
        log.append('finally')


def returning(log):
    try:
        yield 1
    except GeneratorExit:
        log.append('returns instead')
        return


def handlers():
    log = []
    started(lambda: catching(log), 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    started(lambda: returning(log), 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return log


def inner_part(log, tag):
    try:
        yield tag + '1'
        yield tag + '2'
    finally:
        log.append('inner ' + tag)


def delegating(log):
    try:
        yield from inner_part(log, 'a')
        yield from inner_part(log, 'b')
    finally:
        log.append('outer')


def delegated():
    log = []
    got = started(lambda: delegating(log), 3)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, log


def in_handler(log):
    try:
        raise KeyError('k')
    except KeyError:
        try:
            yield 'handling'
        finally:
            log.append('left handler')
    log.append('not reached')


def suspended_in_handler():
    log = []
    got = started(lambda: in_handler(log), 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    try:
        raise ValueError('later')
    except ValueError as exc:
        current = repr(exc)             # the dropped generator's handled exception is not ours
    return got, log, current


async def waiting(log, tag):
    try:
        with Guard(log, tag):
            await Pause(tag)
            await Pause(tag + '!')
    finally:
        log.append('coroutine finally ' + tag)
    return tag


async def waiting_outer(log):
    try:
        return await waiting(log, 'in')
    finally:
        log.append('outer coroutine')


def coroutines():
    log = []

    def drop(make, steps):
        c = make().__await__()
        return [c.send(None) for _ in range(steps)]

    got = [drop(lambda: waiting(log, 'c'), 1)]
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    got.append(drop(lambda: waiting_outer(log), 2))
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, log


async def aticks(log, n):
    try:
        for i in range(n):
            yield i
    finally:
        log.append('async finally')


async def aconsume(log, source, stop):
    try:
        async for v in source:
            log.append(v)
            if v == stop:
                await Pause('stopped at %d' % v)
    finally:
        log.append('consumer finally')


def async_generators():
    log = []

    def drop():
        c = aconsume(log, aticks(log, 10), 2).__await__()
        return c.send(None)

    got = drop()
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, log


def late_source(log):
    try:
        yield 'first'
        source = counting(log, 3)
        for v in source:
            yield v
    finally:
        log.append('consumer, source at %s' % next(source, 'its end'))


def consumer_before_source():
    # The consumer was suspended inside its `try` before its source existed: it is still closed first, and its
    # cleanup finds the source as it left it. (A source that is only the loop's temporary is closed before the
    # consumer's handlers run where references are counted; here, after.)
    log = []
    got = started(lambda: late_source(log), 3)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return got, log


def many():
    log = []

    def one(k):
        try:
            yield k
        finally:
            log.append(k)

    def drop(k):
        g = one(k)
        next(g)
        if k % 3 == 0:
            g.close()

    for k in range(300):
        drop(k)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return len(log), sorted(log) == list(range(300))


def held_by_garbage():
    log = []

    def drop():
        g = counting(log, 4)
        next(g)
        box = {'g': [g]}
        box['self'] = box

    drop()
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return log


def cleanup_allocates():
    out = []

    def worker():
        try:
            yield 0
        finally:
            out.append([str(i) * 3 for i in range(50)])
            out.append({i: [i] for i in range(50)})

    started(worker, 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return len(out), out[0][7], out[1][49]


def collected_inside_generators():
    log = []

    def victim(k):
        try:
            yield k
        finally:
            log.append('victim %d' % k)

    def level(depth):
        if depth == 0:
            started(lambda: victim(1), 1)
            collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
            yield 'bottom'
            started(lambda: victim(2), 1)
            collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
            yield 'again'
        else:
            for v in level(depth - 1):
                yield v

    got = list(level(6))
    return got, log


def revived():
    log = []
    kept = []

    def clinging():
        try:
            yield 1
        finally:
            kept.append(log)
            log.append('ran once')

    started(clinging, 1)
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    return log, len(kept)


CASES = [
    ('plain_finally', plain_finally),
    ('never_started_or_done', never_started_or_done),
    ('nested_order', nested_order),
    ('handlers', handlers),
    ('delegated', delegated),
    ('suspended_in_handler', suspended_in_handler),
    ('coroutines', coroutines),
    ('async_generators', async_generators),
    ('consumer_before_source', consumer_before_source),
    ('many', many),
    ('held_by_garbage', held_by_garbage),
    ('cleanup_allocates', cleanup_allocates),
    ('collected_inside_generators', collected_inside_generators),
    ('revived', revived),
]

EXPECTED = {
    'plain_finally': "([0, 1], ['finally'], ['finally'])",
    'never_started_or_done': "([0, 1, 2], ['finally', 'finally'], ['finally', 'finally'])",
    'nested_order': "([1], ['enter g', 'exit g GeneratorExit', 'inner', 'outer'])",
    'handlers': "['caught exit', 'finally', 'returns instead']",
    'delegated': "(['a1', 'a2', 'b1'], ['inner a', 'inner b', 'outer'])",
    'suspended_in_handler': '([\'handling\'], [\'left handler\'], "ValueError(\'later\')")',
    'coroutines': "([['c'], ['in', 'in!']], ['enter c', 'exit c GeneratorExit', 'coroutine finally c', 'enter in', 'exit in GeneratorExit', 'coroutine finally in', 'outer coroutine'])",
    'async_generators': "('stopped at 2', [0, 1, 2, 'consumer finally', 'async finally'])",
    'consumer_before_source': "(['first', 0, 1], ['consumer, source at 2', 'finally'])",
    'many': '(300, True)',
    'held_by_garbage': "['finally']",
    'cleanup_allocates': "(2, '777', [49])",
    'collected_inside_generators': "(['bottom', 'again'], ['victim 1', 'victim 2'])",
    'revived': "(['ran once'], 1)",
}

for name, fn in CASES:
    got = str(fn())
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
