"""Hot loops without a suspension inside, in generators and coroutines
(compiled since RegCode::no_jit lets suspendable code with such a loop in):
native code runs a generator's frame on a copy of its registers on the value
stack, written back to the object's slots on every way out; a return and
every yield are the interpreter's. Between two yields the consumer changes
what the loop relies on (a global's type, an object's shape, a list's
length); send, throw and close at each suspension; a generator dropped half
way inside a try; exceptions out of the loop. The values are CPython's."""
import gc


def chunks(n, m):
    for i in range(n):
        s = 0
        for j in range(m):
            s += (i ^ j) & 7
        yield s


def hot_then_yield(n):
    for k in range(3):
        total = 0
        for i in range(n):
            total += (i * 7) % 13 + (i >> 3)
        yield total


def floats(n):
    acc = 0.0
    for k in range(4):
        for i in range(n):
            acc += 1.0 / (i + 1)
        yield acc


SCALE = 3


def uses_global(n):
    while True:
        s = 0
        for i in range(n):
            s += i * SCALE
        yield s


class Point:
    def __init__(self, x):
        self.x = x


def uses_field(p, n):
    while True:
        s = 0
        for i in range(n):
            s += p.x + i
        yield s


def uses_list(xs):
    while True:
        s = 0
        for i in range(len(xs)):
            s += xs[i]
        yield s


def drive_global(n):
    global SCALE
    g = uses_global(n)
    out = [next(g), next(g)]
    SCALE = 2.5
    out.append(next(g))
    SCALE = 'x' if False else 7
    out.append(next(g))
    SCALE = 3
    return out


def drive_field(n):
    p = Point(2)
    g = uses_field(p, n)
    out = [next(g), next(g)]
    p.x = 1.5
    out.append(next(g))
    p.y = 9
    p.x = 4
    out.append(next(g))
    del p.x
    try:
        next(g)
    except AttributeError as e:
        out.append('attr')
    return out


def drive_list(n):
    xs = list(range(n))
    g = uses_list(xs)
    out = [next(g), next(g)]
    xs.append(100)
    out.append(next(g))
    del xs[10:]
    out.append(next(g))
    xs[3] = 2.5
    out.append(next(g))
    return out


def echo(n):
    received = []
    total = 0
    while True:
        for i in range(n):
            total += i & 3
        x = yield total
        if x is None:
            break
        received.append(x)
    yield received


def drive_send(n):
    g = echo(n)
    out = [next(g), g.send(1), g.send(2), g.send(None)]
    return out


def guarded(n, log):
    try:
        while True:
            s = 0
            for i in range(n):
                s += i % 5
            yield s
    except ValueError as e:
        log.append('caught %s' % e)
        yield -1
    finally:
        log.append('finally')


def drive_throw(n):
    log = []
    g = guarded(n, log)
    out = [next(g), next(g), g.throw(ValueError('v')), log[:]]
    g.close()
    out.append(log[:])
    return out


def drive_close(n):
    log = []
    g = guarded(n, log)
    out = [next(g)]
    g.close()
    out.append(log[:])
    try:
        next(g)
    except StopIteration:
        out.append('stopped')
    return out


def collect(*over):
    """Collections that find a dropped generator unreachable: a frame's dead
    registers are roots too (TinyPy has no reference counts), so this call's
    sixteen arguments are written over them first."""
    gc.collect()
    gc.collect()


def drive_abandon(n):
    log = []
    g = guarded(n, log)
    out = [next(g), next(g)]
    g = None
    _ = None
    collect(_, _, _, _, _, _, _, _, _, _, _, _, _, _, _, _)
    out.append(log[:])
    return out


def raises_in_loop(xs):
    for k in range(2):
        s = 0
        for x in xs:
            s += 100 // x
        yield s


def drive_raise(xs):
    out = []
    try:
        for v in raises_in_loop(xs):
            out.append(v)
    except ZeroDivisionError:
        out.append('zero')
    return out


def catches_in_loop(xs):
    while True:
        s = 0
        bad = 0
        for x in xs:
            try:
                s += 100 // x
            except ZeroDivisionError:
                bad += 1
        yield s, bad


def drive_catch(xs):
    g = catches_in_loop(xs)
    return [next(g), next(g)]


def allocating(n):
    for k in range(3):
        out = []
        for i in range(n):
            out.append([i, i * 2])
            if i % 500 == 0:
                gc.collect()
        yield sum(p[1] for p in out)


def after_loop(n):
    a = 0
    b = 0.0
    for i in range(n):
        a += i
        b += i * 0.5
    yield a
    yield b
    yield a + b


def calls_in_loop(n):
    def f(x):
        return x * 2 + 1
    total = 0
    for i in range(n):
        total += f(i)
    yield total


async def coro_loop(n):
    s = 0
    for i in range(n):
        s += i % 7
    return s


def run_coro(c):
    try:
        c.send(None)
    except StopIteration as e:
        return e.value


def returns_from_loop(n, stop):
    s = 0
    for i in range(n):
        s += i
        if i == stop:
            return
    yield s


def drive_return(n, stop):
    return list(returns_from_loop(n, stop))


def nested_gens(n):
    def inner(m):
        for k in range(2):
            t = 0
            for i in range(m):
                t += i
            yield t
    for x in inner(n):
        s = 0
        for i in range(n):
            s += x % (i + 1)
        yield s


CALLS = [
    'list(chunks(200, 300))[:5]', 'sum(chunks(2000, 300))', 'sum(chunks(2000, 300))',
    'list(hot_then_yield(100000))', 'list(hot_then_yield(100000))',
    'list(floats(20000))', 'list(floats(20000))',
    'drive_global(5000)', 'drive_global(5000)',
    'drive_field(5000)', 'drive_field(5000)',
    'drive_list(5000)', 'drive_list(5000)',
    'drive_send(5000)', 'drive_send(5000)',
    'drive_throw(5000)', 'drive_throw(5000)',
    'drive_close(5000)', 'drive_abandon(5000)', 'drive_abandon(5000)',
    'drive_raise(list(range(1, 5000)))', 'drive_raise(list(range(1, 5000)) + [0])',
    'drive_raise(list(range(1, 5000)))',
    'drive_catch(list(range(1, 5000)))', 'drive_catch([1, 0, 2] * 2000)',
    'list(allocating(3000))',
    'list(after_loop(50000))', 'list(after_loop(50000))',
    'list(calls_in_loop(30000))', 'list(calls_in_loop(30000))',
    'run_coro(coro_loop(50000))', 'run_coro(coro_loop(50000))',
    'drive_return(5000, 4000)', 'drive_return(5000, 9000)', 'drive_return(5000, 4000)',
    'list(nested_gens(3000))', 'list(nested_gens(3000))',
]


# The value of each call under CPython 3.15.3, in order.
EXPECTED = [
    [1042, 1042, 1042, 1042, 1058],
    2100000,
    2100000,
    [625549992, 625549992, 625549992],
    [625549992, 625549992, 625549992],
    [10.48072821722932, 20.961456434458643, 31.442184651687974, 41.922912868917855],
    [10.48072821722932, 20.961456434458643, 31.442184651687974, 41.922912868917855],
    [37492500, 37492500, 31243750.0, 87482500],
    [37492500, 37492500, 31243750.0, 87482500],
    [12507500, 12507500, 12505000.0, 12517500, 'attr'],
    [12507500, 12507500, 12505000.0, 12517500, 'attr'],
    [12497500, 12497500, 12497600, 45, 44.5],
    [12497500, 12497500, 12497600, 45, 44.5],
    [7500, 15000, 22500, [1, 2]],
    [7500, 15000, 22500, [1, 2]],
    [10000, 10000, -1, ['caught v'], ['caught v', 'finally']],
    [10000, 10000, -1, ['caught v'], ['caught v', 'finally']],
    [10000, ['finally'], 'stopped'],
    [10000, 10000, ['finally']],
    [10000, 10000, ['finally']],
    [482, 482],
    ['zero'],
    [482, 482],
    [(482, 0), (482, 0)],
    [(300000, 2000), (300000, 2000)],
    [8997000, 8997000, 8997000],
    [1249975000, 624987500.0, 1874962500.0],
    [1249975000, 624987500.0, 1874962500.0],
    [900000000],
    [900000000],
    149997,
    149997,
    [],
    [12497500],
    [],
    [2208711, 2208711],
    [2208711, 2208711],
]
assert len(EXPECTED) == len(CALLS)
for call, want in zip(CALLS, EXPECTED):
    got = eval(call)
    assert got == want, (call, got, want)
print('ok')
