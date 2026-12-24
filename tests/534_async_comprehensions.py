"""async for and await in list, set and dict comprehensions."""

EXPECTED = {
    'async_list': '[0, 1, 2, 3]',
    'async_dict_set': '({0: 0, 1: 1, 2: 4}, {0, 1})',
    'async_two_clauses': '[1, 1]',
    'await_in_comp': '[0, 2, 4]',
    'async_await': '[2, 4]',
    'async_closure': '([10, 11], [0, 2])',
    'async_mixed': '([0, 1, 2], [0, 1], 6)',
    'async_outside': 'SyntaxError',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

class ARange:
    def __init__(self, n): self.n = n; self.i = 0
    def __aiter__(self): return self
    async def __anext__(self):
        if self.i >= self.n: raise StopAsyncIteration
        self.i += 1
        return self.i - 1

async def double(v): return v * 2

def run(coro):
    try:
        coro.send(None)
    except StopIteration as stop:
        return stop.value
    raise RuntimeError('suspended')

async def a1(): return [x async for x in ARange(4)]
case('async_list', lambda: run(a1()))
async def a2(): return {x: x * x async for x in ARange(3)}, {x % 2 async for x in ARange(5)}
case('async_dict_set', lambda: run(a2()))
async def a3(): return [x + y async for x in ARange(2) for y in range(2) if x != y]
case('async_two_clauses', lambda: run(a3()))
async def a4(): return [await double(x) for x in range(3)]
case('await_in_comp', lambda: run(a4()))
async def a5(): return [await double(x) async for x in ARange(3) if x]
case('async_await', lambda: run(a5()))
async def a6():
    k = 10
    return [(lambda: x + k)() async for x in ARange(2)], [await double(x) for x in range(2) if (lambda v: v)(x) >= 0]
case('async_closure', lambda: run(a6()))
async def a7(): return [x for x in range(3)], [y async for y in ARange(2)], sum([z async for z in ARange(4)])
case('async_mixed', lambda: run(a7()))
def a8():
    try:
        exec('def f():\n    return [x async for x in y]\n')
        return 'compiled'
    except SyntaxError:
        return 'SyntaxError'
case('async_outside', a8)
