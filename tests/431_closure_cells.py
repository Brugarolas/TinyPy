"""Closures bind names, not values: late binding, shared cells, several levels."""

EXPECTED = {
    'late_bind': '5',
    'lambda_comp': '[2, 2, 2]',
    'lambda_loop': '[2, 2, 2]',
    'lambda_default': '[0, 1, 2]',
    'rebind_after': '11',
    'recursion': '720',
    'mutual': '(True, True)',
    'two_levels': '2',
    'mutate': '[1, 2]',
    'global_from_nested': 'global',
    'builtin_from_nested': '3',
    'maybe_unbound_T': '1',
    'maybe_unbound_F': "EXC NameError cannot access free variable 'v' where it is not associated with a value in enclosing scope",
    'sees_update': "('a', 'b')",
    'factory': '[0, 1, 2]',
    'genexpr_late': '[10, 11, 12]',
    'counter_list': '3',
    'decorated_recursion': '4',
    'nested_mix': '15',
    'except_var': 'NameError',
    'default_snapshot': '1',
    'def_loop': '[2, 2, 2]',
    'for_target': '3',
    'deleted': "EXC NameError cannot access free variable 'x' where it is not associated with a value in enclosing scope",
    'params': "('A', 3, (4,), ['z'])",
    'key_lambda': '[3, 2, 1]',
    'generator_closure': '[3, 3, 3]',
    'comp_in_nested': '[5, 6]',
    'import_capture': '2',
    'with_var': 'True',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

G = 'global'

def c1():
    def g(): return v
    v = 5
    return g()
case('late_bind', c1)

def c2():
    fs = [lambda: i for i in range(3)]
    return [f() for f in fs]
case('lambda_comp', c2)

def c3():
    fs = []
    for i in range(3):
        fs.append(lambda: i)
    return [f() for f in fs]
case('lambda_loop', c3)

def c4():
    fs = []
    for i in range(3):
        fs.append(lambda i=i: i)
    return [f() for f in fs]
case('lambda_default', c4)

def c5():
    n = 0
    def inc():
        return n + 1
    n = 10
    return inc()
case('rebind_after', c5)

def c6():
    def fact(n):
        return 1 if n <= 1 else n * fact(n - 1)
    return fact(6)
case('recursion', c6)

def c7():
    def even(n): return True if n == 0 else odd(n - 1)
    def odd(n): return False if n == 0 else even(n - 1)
    return even(10), odd(7)
case('mutual', c7)

def c8():
    x = 1
    def a():
        def b():
            return x
        return b
    x = 2
    return a()()
case('two_levels', c8)

def c9():
    acc = []
    def add(v):
        acc.append(v)
    add(1); add(2)
    return acc
case('mutate', c9)

def c10():
    def g(): return G
    return g()
case('global_from_nested', c10)

def c11():
    def g(): return len([1, 2, 3])
    return g()
case('builtin_from_nested', c11)

def c12(c):
    if c: v = 1
    def g(): return v
    return g()
case('maybe_unbound_T', lambda: c12(True))
case('maybe_unbound_F', lambda: c12(False))

def c13():
    x = 'a'
    def g(): return x
    r1 = g()
    x = 'b'
    return r1, g()
case('sees_update', c13)

def c14():
    def make(k):
        def f(): return k
        return f
    fs = [make(i) for i in range(3)]
    return [f() for f in fs]
case('factory', c14)

def c16():
    x = 1
    g = (x + i for i in range(3))
    x = 10
    return list(g)
case('genexpr_late', c16)

def c17():
    def counter():
        c = [0]
        def step():
            c[0] += 1
            return c[0]
        return step
    s = counter()
    s(); s()
    return s()
case('counter_list', c17)

def c18():
    def deco(f):
        def w(*a): return f(*a) + 1
        return w
    @deco
    def h(n): return n if n == 0 else h(n - 1)
    return h(3)
case('decorated_recursion', c18)

def c19():
    x = 5
    def g():
        y = x * 2
        def h(): return x + y
        return h()
    return g()
case('nested_mix', c19)

def c20():
    try:
        raise ValueError('boom')
    except ValueError as e:
        f = lambda: e
    try:
        return repr(f())
    except NameError as ne:
        return 'NameError'
case('except_var', c20)

def c21():
    x = 1
    def g(x=x): return x
    x = 2
    return g()
case('default_snapshot', c21)

def c22():
    fs = []
    for i in range(3):
        def f(): return i
        fs.append(f)
    return [f() for f in fs]
case('def_loop', c22)

def c23():
    def g(): return x
    for x in range(4): pass
    return g()
case('for_target', c23)

def c24():
    x = 1
    def g(): return x
    del x
    return g()
case('deleted', c24)

def c25(a, b=2, *args, **kw):
    def g(): return a, b, args, sorted(kw)
    a = 'A'
    return g()
case('params', lambda: c25(1, 3, 4, z=1))

def c26():
    data = [3, 1, 2]
    k = 10
    return sorted(data, key=lambda v: -v * k)
case('key_lambda', c26)

def c27():
    def outer_gen():
        t = 0
        for i in range(3):
            t += i
            yield (lambda: t)
    return [f() for f in list(outer_gen())]
case('generator_closure', c27)

def c28():
    x = 0
    def g():
        return [x + i for i in range(2)]
    x = 5
    return g()
case('comp_in_nested', c28)

def c29():
    import math
    def g(): return math.floor(2.5)
    return g()
case('import_capture', c29)

def c30():
    with open(__file__, 'r') as fh:
        g = lambda: fh.closed
    return g()
case('with_var', c30)
