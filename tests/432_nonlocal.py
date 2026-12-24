"""nonlocal, and what a closure sees when its names are rebound."""

EXPECTED = {
    'nonlocal_counter': '(3, 3)',
    'nonlocal_independent': '(3, 10)',
    'nonlocal_two_levels': "('changed', 'changed')",
    'nonlocal_nearest': '(3, 1)',
    'nonlocal_del': 'UnboundLocalError',
    'nonlocal_rebind': '[1, 2]',
    'nonlocal_generator': '[1, 2, 3]',
    'nonlocal_through': '10',
    'nonlocal_recursive': '7',
    'nonlocal_chain': '(3, 3)',
    'loop_default': '[0, 1, 2]',
    'reader_writer': '12',
    'nonlocal_params': '(2, 1)',
    'finally_bind': 'f',
    'recursive_append': '[3, 2, 1]',
    'mutual3': '(0, 0)',
    'recursive_defaults': '832040',
    'recursive_lambda': '120',
    'pre_assigned_rebound': '5',
    'tuple_local_capture': '[1, 3, 5]',
    'tuple_virtual': '6125',
    'late_k': '6',
    'lexical_not_dynamic': '1',
    'curry': '6',
    'decorator_factory': "('AB', ['a', 'b'])",
    'nonlocal_param': '(11, 12, 13)',
    'inner_rebound': '(2, 0)',
    'nonlocal_hot': '499500',
    'nonlocal_nobinding': 'SyntaxError',
    'gen_lambda': '([0, 2, 4], [4, 4, 4])',
    'global_in_nested': 'gx',
    'loop_rebind_after': '[1, 5, 6]',
    'rebinding_recursive_name': '2',
    'late_then_rebind': '[0, 2, 4, 10]',
    'loop_def_defaults': "('a1', 'b2')",
    'iterator_capture': '(0, 1, [2, 3, 4])',
    'forward_ref': '[0, 10, 20]',
    'mutated_object': '9',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

def n1():
    c = 0
    def inc():
        nonlocal c
        c += 1
        return c
    inc(); inc()
    return inc(), c
case('nonlocal_counter', n1)

def n2():
    def make():
        total = 0
        def add(v):
            nonlocal total
            total += v
            return total
        return add
    a, b = make(), make()
    a(1); a(2); b(10)
    return a(0), b(0)
case('nonlocal_independent', n2)

def n3():
    x = 'outer'
    def mid():
        def inner():
            nonlocal x
            x = 'changed'
        inner()
        return x
    return mid(), x
case('nonlocal_two_levels', n3)

def n4():
    x = 1
    def mid():
        x = 2
        def inner():
            nonlocal x
            x = 3
        inner()
        return x
    return mid(), x
case('nonlocal_nearest', n4)

def n5():
    x = 0
    def g():
        nonlocal x
        del x
    g()
    try:
        return x
    except NameError as e:
        return type(e).__name__
case('nonlocal_del', n5)

def n6():
    items = []
    def add(v):
        nonlocal items
        items = items + [v]
    add(1); add(2)
    return items
case('nonlocal_rebind', n6)

def n7():
    def gen():
        n = 0
        def bump():
            nonlocal n
            n += 1
        for _ in range(3):
            bump()
            yield n
    return list(gen())
case('nonlocal_generator', n7)

def n8():
    n = 0
    def outer_inc():
        def inner_inc():
            nonlocal n
            n += 5
        inner_inc()
        inner_inc()
    outer_inc()
    return n
case('nonlocal_through', n8)

def n9():
    count = 0
    def visit(node):
        nonlocal count
        count += 1
        for ch in node:
            visit(ch)
    visit([[[], []], [[[]]]])
    return count
case('nonlocal_recursive', n9)

def n10():
    x = 1
    def f():
        nonlocal x
        x = 2
        def g():
            nonlocal x
            x = 3
            return x
        return g
    r = f()()
    return r, x
case('nonlocal_chain', n10)

def n11():
    funcs = []
    for i in range(3):
        def f(i=i):
            nonlocal_like = i
            return nonlocal_like
        funcs.append(f)
    return [f() for f in funcs]
case('loop_default', n11)

def n12():
    x = 10
    def reader(): return x
    def writer():
        nonlocal x
        x += 1
    writer(); writer()
    return reader()
case('reader_writer', n12)

def n13(a, b):
    def swap():
        nonlocal a, b
        a, b = b, a
    swap()
    return a, b
case('nonlocal_params', lambda: n13(1, 2))

def n14():
    def outer():
        try:
            pass
        finally:
            v = 'f'
        def g(): return v
        return g()
    return outer()
case('finally_bind', n14)

def n15():
    acc = []
    def walk(n):
        if n == 0: return
        acc.append(n)
        walk(n - 1)
    walk(3)
    return acc
case('recursive_append', n15)

def n16():
    def a(n): return n if n <= 0 else b(n - 1)
    def b(n): return n if n <= 0 else c(n - 1)
    def c(n): return n if n <= 0 else a(n - 2)
    return a(10), b(3)
case('mutual3', n16)

def n17():
    def fib(n, memo={}):
        if n < 2: return n
        if n not in memo: memo[n] = fib(n - 1) + fib(n - 2)
        return memo[n]
    return fib(30)
case('recursive_defaults', n17)

def n18():
    f = lambda n: 1 if n < 2 else n * f(n - 1)
    return f(5)
case('recursive_lambda', n18)

def n19():
    g = None
    def f(): return g
    g = 5
    return f()
case('pre_assigned_rebound', n19)

def n20():
    out = []
    for i in range(3):
        p = (i, i + 1)
        g = lambda: p
        out.append(g()[1] + p[0])
    return out
case('tuple_local_capture', n20)

def n21(n):
    out = []
    for i in range(n):
        p = (i, i * 2)
        q = p[0] + p[1]
        out.append((lambda: p)()[1] + q)
    return sum(out)
case('tuple_virtual', lambda: [n21(50) for _ in range(300)][-1])

def n22():
    class_like = {}
    def method(self): return self['v'] * k
    k = 3
    class_like['m'] = method
    return class_like['m']({'v': 2})
case('late_k', n22)

def n23():
    x = 1
    def f():
        return x
    def g():
        x = 2
        return f()
    return g()
case('lexical_not_dynamic', n23)

def n24():
    def outer(x):
        def inner(y):
            def innermost(z):
                return x + y + z
            return innermost
        return inner
    return outer(1)(2)(3)
case('curry', n24)

def n25():
    handlers = {}
    def register(name):
        def deco(fn):
            handlers[name] = fn
            return fn
        return deco
    @register('a')
    def ha(): return 'A'
    @register('b')
    def hb(): return ha() + 'B'
    return handlers['b'](), sorted(handlers)
case('decorator_factory', n25)

def n26():
    def counter(start):
        def nxt():
            nonlocal start
            start += 1
            return start
        return nxt
    c = counter(10)
    return c(), c(), c()
case('nonlocal_param', n26)

def n27():
    x = 0
    def f():
        x = 1
        def g():
            return x
        x = 2
        return g
    return f()(), x
case('inner_rebound', n27)

def n28():
    total = 0
    def add(n):
        nonlocal total
        total += n
    for i in range(1000):
        add(i)
    return total
case('nonlocal_hot', n28)

def n29():
    try:
        exec("def f():\n    nonlocal zz\n    zz = 1\n")
        return 'compiled'
    except SyntaxError as e:
        return 'SyntaxError'
case('nonlocal_nobinding', n29)

def n30():
    def gen(k):
        for i in range(3):
            yield (lambda: i * k)
    return [f() for f in gen(2)], [f() for f in list(gen(2))]
case('gen_lambda', n30)

X = 'gx'
def n31():
    def f():
        global X
        return X
    X = 'local'
    return f()
case('global_in_nested', n31)

def n32():
    v = 1
    def f():
        return v
    r = [f()]
    for v in range(5, 7):
        r.append(f())
    return r
case('loop_rebind_after', n32)

def n33():
    def f(n):
        if n == 0: return 0
        return n + f(n - 1)
    g = f
    f = lambda n: -1
    return g(3)
case('rebinding_recursive_name', n33)

def n34():
    res = []
    def cb(x): res.append(x * m)
    m = 2
    for i in range(3): cb(i)
    m = 10
    cb(1)
    return res
case('late_then_rebind', n34)

def n35():
    fs = {}
    for name in ('a', 'b'):
        def handler(v, name=name): return name + str(v)
        fs[name] = handler
    return fs['a'](1), fs['b'](2)
case('loop_def_defaults', n35)

def n36():
    it = iter(range(5))
    def take(): return next(it)
    return take(), take(), list(it)
case('iterator_capture', n36)

def n37():
    def f():
        return [g(i) for i in range(3)]
    def g(i): return i * 10
    return f()
case('forward_ref', n37)

def n38():
    x = [1]
    def f(): return x[0]
    x.append(2)
    x[0] = 9
    return f()
case('mutated_object', n38)
