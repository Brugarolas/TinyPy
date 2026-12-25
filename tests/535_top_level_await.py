"""Top-level await: `await`, `async for`, `async with` and asynchronous comprehensions in module code
(no coroutine to suspend: the awaitable runs to completion, resumed with None when it yields)."""

EXPECTED = [
    'expr 42',
    'assign (10, (10, None))',
    "arith 14 [8, (10,)] {'k': 12}",
    'nested call 8',
    'if ok',
    'for 12',
    'while 3',
    'caught boom',
    'finally 14',
    'outer caught',
    'TypeError',
    'TypeError',
    "async for [0, 1, 2, 'else']",
    'async for break [0, 1]',
    'in with A',
    'in with B C',
    "with raised 'passes'",
    'loop with LOOP1',
    'listcomp [0, 1, 2] [0, 2, 4] [2, 3]',
    'setdict {0, 1} {0: 0, 1: 2}',
    'agen expr [0, 2, 4]',
    'mixed [1, 2] 4',
    'ternary 6 3',
    'fstring 4-   6',
    'var 18',
    'RuntimeError',
    'filter comp [0, 4]',
    "events [('pause', 10), ('pause', 0), ('pause', 1), ('pause', 2), ('pause', 0), ('pause', 1), ('pause', 2), ('enter', 'a'), ('exit', 'a', None), ('enter', 'b'), ('enter', 'c'), ('exit', 'c', None), ('exit', 'b', None), ('enter', 'd'), ('exit', 'd', 'KeyError'), ('enter', 'e'), ('exit', 'e', 'KeyError'), ('enter', 'loop0'), ('exit', 'loop0', None), ('enter', 'loop1'), ('exit', 'loop1', None), ('pause', 0), ('pause', 1), ('pause', 2), ('pause', 0), ('pause', 1), ('pause', 0), ('pause', 1)]",
    'hot loop 399980008',
    'hot while 3000',
    'exec 8',
    'eval 10',
    'exec in def 12',
    'SyntaxError',
    'SyntaxError',
    'SyntaxError',
    'SyntaxError',
    'SyntaxError',
    'SyntaxError',
]

_log = []
def show(*args):
    _log.append(' '.join(str(a) for a in args))

events = []

class Pause:
    def __init__(self, value): self.value = value
    def __await__(self):
        events.append(('pause', self.value))
        sent = yield self.value
        return (self.value, sent)

async def leaf(x):
    return x * 2

async def chain(x):
    a = await leaf(x)
    b = await Pause(a)
    return a, b

async def boom():
    await leaf(1)
    raise ValueError('boom')

async def agen(n):
    for i in range(n):
        await Pause(i)
        yield i

class ACM:
    def __init__(self, name, swallow=False): self.name = name; self.swallow = swallow
    async def __aenter__(self):
        events.append(('enter', self.name)); await leaf(0); return self.name.upper()
    async def __aexit__(self, t, v, tb):
        events.append(('exit', self.name, t.__name__ if t else None)); return self.swallow

show('expr', await leaf(21))
x = await chain(5)
show('assign', x)
show('arith', await leaf(1) + await leaf(2) * 3, [await leaf(4), (await leaf(5),)], {'k': await leaf(6)})
show('nested call', await leaf(await leaf(await leaf(1))))
if await leaf(0) == 0:
    show('if ok')
total = 0
for i in range(4):
    total += await leaf(i)
    if i == 2:
        continue
show('for', total)
n = 0
while await leaf(n) < 6:
    n += 1
show('while', n)
try:
    await boom()
except ValueError as e:
    show('caught', e)
try:
    try:
        await boom()
    finally:
        show('finally', await leaf(7))
except ValueError:
    show('outer caught')
try:
    await 5
except TypeError as e:
    show('TypeError')
try:
    await agen(2)
except TypeError as e:
    show('TypeError')
out = []
async for v in agen(3):
    out.append(v)
else:
    out.append('else')
show('async for', out)
out = []
async for v in agen(10):
    if v == 2: break
    out.append(v)
else:
    out.append('else')
show('async for break', out)
async with ACM('a') as a:
    show('in with', a)
async with ACM('b') as b, ACM('c') as c:
    show('in with', b, c)
async with ACM('d', swallow=True):
    raise KeyError('swallowed')
try:
    async with ACM('e'):
        raise KeyError('passes')
except KeyError as e:
    show('with raised', e)
for k in range(2):
    async with ACM('loop%d' % k) as name:
        if k == 0: continue
        show('loop with', name)
show('listcomp', [v async for v in agen(3)], [await leaf(v) for v in range(3)], [v + await leaf(1) async for v in agen(2) if v or await leaf(1)])
show('setdict', {v async for v in agen(2)}, {v: await leaf(v) for v in range(2)})
g = (await leaf(v) for v in range(3))
show('agen expr', [v async for v in g])
def sync():
    return [1, 2]
show('mixed', [y for y in sync()], await leaf(len(sync())))
w = await leaf(3) if await leaf(1) else await leaf(4)
show('ternary', w, (lambda q: q + 1)(await leaf(1)))
show('fstring', f'{await leaf(2)}-{await leaf(3):>4}')
coro = leaf(9)
show('var', await coro)
try:
    await coro
except RuntimeError as e:
    show('RuntimeError')
z = [await leaf(i) for i in range(3) if await leaf(i) != 2]
show('filter comp', z)
show('events', events)

hot = 0
for i in range(20000):
    hot += await leaf(i)
    if i % 5000 == 0:
        hot += [await leaf(j) for j in range(2)][1]
show('hot loop', hot)
k = 0
while k < 3000:
    async for v in agen(1):
        k += await leaf(1)
show('hot while', k)
exec('r = await leaf(4)\nshow("exec", r)')
show('eval', eval('await leaf(5)'))
def inner():
    exec('show("exec in def", await leaf(6))')
inner()
for bad in ('class A:\n    x = await f()', 'def g():\n    return await f()', 'h = lambda: await f()',
            'def g():\n    async for x in y: pass', 'class A:\n    async with y: pass',
            'def g():\n    return [x async for x in y]'):
    try:
        compile(bad, '<bad>', 'exec')
        show('compiled', bad)
    except SyntaxError:
        show('SyntaxError')

for _i, (_got, _want) in enumerate(zip(_log, EXPECTED)):
    assert _got == _want, (_i, _got, _want)
assert len(_log) == len(EXPECTED), (len(_log), len(EXPECTED))
