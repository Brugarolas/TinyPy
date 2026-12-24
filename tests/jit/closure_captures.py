"""Closures in hot code: values captured from locals that loops computed, cells
rebound in loops, a nested function calling itself."""
def after_loop(n):
    total = 0
    x = 0.5
    for i in range(n):
        total += i
        x = x * 1.0001 + 0.1
    return (lambda: (total, x))

def in_loop(n):
    k = 3
    base = 2.5
    acc = 0
    for i in range(n):
        f = lambda v: v * k + base
        acc += f(i)
    return acc

def tuple_virtual(n):
    s = 0
    for i in range(n):
        p = (i, i * 2)
        q = p[0] + p[1]
        s += (lambda: p)()[1] + q
    return s

def cell_hot(n):
    count = 0
    def bump(d):
        nonlocal count
        count += d
    for i in range(n):
        bump(i & 3)
    return count

def recursive_inner(n):
    def fib(k): return k if k < 2 else fib(k - 1) + fib(k - 2)
    return fib(n)

def sum_closure(n):
    data = list(range(n))
    scale = 3
    def scaled(i): return data[i] * scale
    t = 0
    for i in range(n):
        t += scaled(i)
    return t

def late_cell(n):
    def get(): return v
    v = 0
    t = 0
    for i in range(n):
        v = i
        t += get()
    return t

def loop_carried_then_capture(n):
    a = 0
    b = 1
    for i in range(n):
        a, b = b, (a + b) % 1000003
    g = lambda: a + b
    c = 0
    for j in range(n):
        c += j
    return g() + c

def float_capture(n):
    x = 0.0
    for i in range(n):
        x += i * 0.5
    y = x * 2.0
    f = lambda: x + y
    return f()

def main():
    r = []
    for rep in range(30):
        r = [after_loop(2000)(), in_loop(2000), tuple_virtual(2000), cell_hot(2000),
             recursive_inner(15), sum_closure(2000), late_cell(2000),
             loop_carried_then_capture(3000), float_capture(2000)]
    assert r == [(1999000, 222.00124028035134), 6002000.0, 9995000, 3000, 610, 5997000, 1999000,
                 5896379, 2998500.0], r


main()
