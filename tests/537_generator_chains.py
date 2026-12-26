"""Generators, coroutines and async generators resumed by one another: chains deeper than the recursion limit allows
calls to be, values, exceptions and suspensions going through every level, and the ways a chain is left half way."""
import sys

if hasattr(sys, 'implementation'):
    sys.setrecursionlimit(50000)    # the reference implementation counts a resumed generator as a call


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


def plain_primes(n):
    out = []
    k = 2
    while len(out) < n:
        if all(k % p for p in out):
            out.append(k)
        k += 1
    return out


# ---- a sieve of async generators, each filter awaiting the one before
async def numbers():
    i = 2
    while True:
        yield i
        i += 1


async def sift(source, prime):
    async for i in source:
        if i % prime != 0:
            yield i


async def sieve(n):
    out = []
    source = numbers()
    for k in range(n):
        prime = await source.__anext__()
        out.append(prime)
        source = sift(source, prime)
    return out


def deep_async_sieve():
    primes = run(sieve(1300))[0]
    return primes == plain_primes(1300), primes[-1], sys.getrecursionlimit() >= 1000


# ---- the same with plain generators and `for`
def count_from(k):
    while True:
        yield k
        k += 1


def strain(source, prime):
    for i in source:
        if i % prime:
            yield i


def deep_sync_sieve():
    out = []
    source = count_from(2)
    for k in range(1200):
        prime = next(source)
        out.append(prime)
        source = strain(source, prime)
    return out == plain_primes(1200), out[-1]


# ---- every level passes values on, calls a function, and the chain ends
def helper(a, b, c):
    return a + b * c


def relay(source, k):
    for v in source:
        yield helper(v, k, 0) + (k & 1)
    return k


def pipeline(depth, n):
    source = iter(range(n))
    for k in range(depth):
        source = relay(source, k)
    return sum(source)


async def arelay(source, k):
    async for v in source:
        yield helper(v, k, 0) + (k & 1)


async def afrom(n):
    for i in range(n):
        yield i


async def apipeline(depth, n):
    source = afrom(n)
    for k in range(depth):
        source = arelay(source, k)
    total = 0
    async for v in source:
        total += v
    return total


# ---- an exception from the bottom goes through every level; a level may catch it
def failing(n):
    for i in range(n):
        yield i
    raise ValueError('bottom %d' % n)


def guarded(source, tag, log):
    try:
        for v in source:
            yield v
    finally:
        log.append(tag)


def catching(source, log):
    try:
        for v in source:
            yield v
    except ValueError as e:
        log.append('caught ' + str(e))
        yield -1


def errors_through():
    log = []
    chain = guarded(guarded(failing(3), 'a', log), 'b', log)
    got = []
    try:
        for v in chain:
            got.append(v)
    except ValueError as e:
        got.append(str(e))
    after = list(chain)
    log2 = []
    chain2 = guarded(catching(guarded(failing(2), 'x', log2), log2), 'y', log2)
    return got, log, after, list(chain2), log2


async def afailing(n):
    for i in range(n):
        yield i
    raise KeyError('abottom')


async def aguarded(source, tag, log):
    try:
        async for v in source:
            yield v
    finally:
        log.append(tag)


async def acollect(source):
    got = []
    try:
        async for v in source:
            got.append(v)
    except KeyError as e:
        got.append(repr(e))
    try:
        await source.__anext__()
        got.append('more')
    except StopAsyncIteration:
        got.append('stopped')
    return got


def aerrors_through():
    log = []
    return run(acollect(aguarded(aguarded(afailing(3), 'a', log), 'b', log)))[0], log


# ---- a level that suspends inside (a real await) while the levels above wait for it
async def slow(n):
    for i in range(n):
        got = await Pause('p%d' % i)
        yield i if got is None else got


async def aouter(source):
    async for v in source:
        yield v * 10


async def aconsume(source):
    out = []
    async for v in source:
        out.append(v)
    return out


def suspended_inside():
    return run(aconsume(aouter(aouter(slow(3)))))


def sent_through_suspension():
    # values sent into the outermost coroutine reach the Pause at the bottom
    it = aconsume(aouter(slow(2))).__await__()
    trail = [it.send(None)]
    try:
        trail.append(it.send(7))
        trail.append(it.send(8))
        trail.append(it.send(9))
    except StopIteration as e:
        trail.append(e.value)
    return trail


def thrown_into_suspension():
    log = []
    it = aconsume(aguarded(aouter(aguarded(slow(3), 'in', log)), 'out', log)).__await__()
    trail = [it.send(None), it.send(None)]
    try:
        it.throw(RuntimeError('stop it'))
    except RuntimeError as e:
        trail.append(str(e))
    return trail, log


def closed_while_suspended():
    log = []
    coro = aconsume(aguarded(aouter(aguarded(slow(3), 'in', log)), 'out', log))
    it = coro.__await__()
    trail = [it.send(None)]
    coro.close()
    return trail, log


# ---- leaving a loop half way, and coming back to the generator another way
def left_half_way():
    log = []
    g = guarded(guarded(iter(range(10)), 'a', log), 'b', log)
    got = []
    for v in g:
        got.append(v)
        if v == 2:
            break
    got.append(next(g))
    got.extend(list(g)[:2])
    more = guarded(count_from(5), 'c', log)
    first = [next(more), more.send(None), next(more)]
    more.close()
    return got, log, first


async def aleft_half_way():
    log = []
    inner = aguarded(afrom(10), 'a', log)
    g = aguarded(inner, 'b', log)
    got = []
    async for v in g:
        got.append(v)
        if v == 2:
            break
    got.append(await g.__anext__())
    got.append(await g.asend(None))
    await g.aclose()
    try:
        await g.__anext__()
    except StopAsyncIteration:
        got.append('closed')
    got.append(await inner.__anext__())     # the inner one was only left waiting
    await inner.aclose()
    return got, log


# ---- send(), throw() and return values through `yield from`
def echo():
    total = 0
    while True:
        got = yield total
        if got is None:
            return total
        total += got


def delegating(n):
    results = []
    for k in range(n):
        results.append((yield from echo()))
    return results


def outer_delegating():
    return (yield from delegating(2))


def sent_and_returned():
    g = outer_delegating()
    trail = [next(g), g.send(3), g.send(4), g.send(None), g.send(10)]
    try:
        g.send(None)
    except StopIteration as e:
        trail.append(e.value)
    h = outer_delegating()
    next(h)
    try:
        h.throw(KeyError('thrown'))
    except KeyError as e:
        trail.append(repr(e))
    return trail


# ---- coroutines awaiting coroutines
async def leaf(x):
    return x + 1


async def branch(x, depth):
    if depth == 0:
        return await leaf(x)
    return await branch(x, depth - 1) + await branch(x + 1, depth - 1)


async def awaiting_tree():
    total = 0
    for i in range(50):
        total += await branch(i, 5)
    return total


async def bad_awaits():
    out = []
    c = leaf(1)
    out.append(await c)
    try:
        await c
    except RuntimeError:
        out.append('reused')
    try:
        await numbers()
    except TypeError:
        out.append('not awaitable')
    return out


# ---- misuse: a generator resumed while it runs
def reentrant():
    out = []

    def body():
        try:
            next(g)
        except ValueError:
            out.append('already executing')
        yield 1

    g = body()
    out.append(next(g))

    async def abody():
        try:
            await ag.__anext__()
        except RuntimeError:
            out.append('already running')
        yield 2

    ag = abody()
    out.append(run(ag.__anext__())[0])
    return out


# ---- a generator that resumes a new one of itself for ever
def endless(n):
    for v in endless(n + 1):
        yield v


async def aendless(n):
    async for v in aendless(n + 1):
        yield v


async def cendless(n):
    return await cendless(n + 1)


def runaway():
    out = []
    try:
        next(endless(0))
    except RecursionError:
        out.append('for')
    try:
        run(aendless(0).__anext__())
    except RecursionError:
        out.append('async for')
    try:
        run(cendless(0))
    except RecursionError:
        out.append('await')
    return out, pipeline(30, 50)


# ---- what a frame's registers are used for besides values: classes, closures, locals()
def defining():
    class First:
        tag = 'first'

        def name(self):
            return self.tag

    yield First

    class Second(First):
        tag = 'second'

        def name(self):
            return super().name() + '!'

    yield Second
    adders = [lambda x, k=k: x + k for k in range(3)]
    scale = 10
    yield [f(scale) for f in adders]
    yield sorted(k for k in locals() if not k.startswith('_'))


def defined_in_generators():
    out = []
    for item in defining():
        if isinstance(item, type):
            out.append(item().name())
        else:
            out.append(item)

    def methods():
        def plain(self):
            return 'plain'
        yield plain

    class Holder:
        taken = list(methods())[0]
        own = [n * 2 for n in (v for v in range(3))]

    out.append((Holder().taken(), Holder.own))
    return out


# ---- resumed from different depths of the value stack
def wide(a, b, c, d, e, f, g, h):
    return a + b + c + d + e + f + g + h


def stepping():
    k = 0
    while True:
        k += wide(k, 1, 2, 3, 4, 5, 6, 7)
        yield k


def deeper(g, depth):
    if depth == 0:
        return next(g)
    return deeper(g, depth - 1) + depth


def from_many_depths():
    g = stepping()
    return [next(g), deeper(g, 3), sum(x for x in (next(g), deeper(g, 40))), list(zip(g, range(2))), deeper(g, 200)]


CASES = [
    ('deep_async_sieve', deep_async_sieve),
    ('deep_sync_sieve', deep_sync_sieve),
    ('pipeline', lambda: (pipeline(1100, 7), pipeline(3, 2000), pipeline(0, 5))),
    ('apipeline', lambda: (run(apipeline(1100, 7))[0], run(apipeline(2, 2000))[0], run(apipeline(0, 5))[0])),
    ('errors_through', errors_through),
    ('aerrors_through', aerrors_through),
    ('suspended_inside', suspended_inside),
    ('sent_through_suspension', sent_through_suspension),
    ('thrown_into_suspension', thrown_into_suspension),
    ('closed_while_suspended', closed_while_suspended),
    ('left_half_way', left_half_way),
    ('aleft_half_way', lambda: run(aleft_half_way())[0]),
    ('sent_and_returned', sent_and_returned),
    ('awaiting_tree', lambda: run(awaiting_tree())[0]),
    ('bad_awaits', lambda: run(bad_awaits())[0]),
    ('reentrant', reentrant),
    ('runaway', runaway),
    ('defined_in_generators', defined_in_generators),
    ('from_many_depths', from_many_depths),
]

EXPECTED = {
    'deep_async_sieve': '(True, 10657, True)',
    'deep_sync_sieve': '(True, 9733)',
    'pipeline': '(3871, 2001000, 10)',
    'apipeline': '(3871, 2001000, 10)',
    'errors_through': "([0, 1, 2, 'bottom 3'], ['a', 'b'], [], [0, 1, -1], ['x', 'caught bottom 2', 'y'])",
    'aerrors_through': '([0, 1, 2, "KeyError(\'abottom\')", \'stopped\'], [\'a\', \'b\'])',
    'suspended_inside': "([0, 100, 200], ['p0', 'p1', 'p2'])",
    'sent_through_suspension': "['p0', 'p1', [70, 80]]",
    'thrown_into_suspension': "(['p0', 'p1', 'stop it'], ['in', 'out'])",
    'closed_while_suspended': "(['p0'], ['in', 'out'])",
    'left_half_way': "([0, 1, 2, 3, 4, 5], ['a', 'b', 'c'], [5, 6, 7])",
    'aleft_half_way': "([0, 1, 2, 3, 4, 'closed', 5], ['b', 'a'])",
    'sent_and_returned': '[0, 3, 7, 0, 10, [7, 10], "KeyError(\'thrown\')"]',
    'awaiting_tree': '44800',
    'bad_awaits': "[2, 'reused', 'not awaitable']",
    'reentrant': "['already executing', 1, 'already running', 2]",
    'runaway': "(['for', 'async for', 'await'], 1975)",
    'defined_in_generators': "['first', 'second!', [10, 11, 12], ['First', 'Second', 'adders', 'scale'], ('plain', [0, 2, 4])]",
    'from_many_depths': '[28, 90, 1436, [(868, 0), (1764, 1)], 27240]',
}

for name, fn in CASES:
    got = str(fn())
    assert got == EXPECTED[name], (name, got, EXPECTED[name])
