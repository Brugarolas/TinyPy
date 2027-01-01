# The value stack as a root (vm.c, VM__clear_dead_stack): the collector traces
# it up to the stack pointer. A frame of the interpreter lends its call window
# to the function it calls, whose registers then begin inside the caller's; a
# callee with fewer registers runs with the stack pointer below the caller's
# limit, and what it calls in turn (a larger function, a generator, a call
# with keywords, a construction, an operator's method) writes on the caller's
# dead registers above. A collection there does not see them; the return
# makes them roots again, of objects that are gone by then.
#
# Each case below is that shape: `wide` functions have many registers and
# call a small one that leaves something above its own, with collections on
# both sides. When os is available the workload runs again in a child with
# TINYPY_GC_EVACUATE=all (every collection moves everything and overwrites
# what it frees), TINYPY_GC_VERIFY=1 (a reference to what is not an object
# stops the program) and TINYPY_GC_STACK=poison, and once more with
# TINYPY_GC_STRESS=1 on top (a collection at every call and jump back).
import gc
import sys

class Box:
    def __init__(self, v):
        self.v = v

class Num:
    def __init__(self, v):
        self.v = v
    def __add__(self, other):
        t = Box(self.v)
        u = Box(other.v)
        w = Box((t, u))
        return Num(w.v[0].v + w.v[1].v)

# --- what a small callee leaves above its registers --------------------------

def deep(n):                # more registers than its caller
    a0 = Box(n); a1 = Box(a0); a2 = Box(a1); a3 = Box(a2)
    a4 = Box(a3); a5 = Box(a4); a6 = Box(a5); a7 = Box(a6)
    b0 = Box(str(n)); b1 = Box(b0); b2 = Box(b1); b3 = Box(b2)
    b4 = Box(b3); b5 = Box(b4); b6 = Box(b5); b7 = Box(b6)
    return a7.v.v.v.v.v.v.v.v + len(b7.v.v.v.v.v.v.v.v)

def small_call(n):
    r = deep(n)
    gc.collect()
    return r

def gen_boxes(n):
    for i in range(n):
        b = Box(i)
        c = Box(b)
        d = Box((b, c, str(i)))
        yield d.v[1].v.v + len(d.v[2])

def small_generator(n):
    s = 0
    for v in gen_boxes(n % 7 + 3):
        s += v
    gc.collect()
    return s

def gen_shift(n):
    for i in range(n):
        yield i

def small_bigint(n):
    big = 0
    for v in gen_shift(n % 5 + 4):
        big += (v + n) << 70
    gc.collect()
    return big

def keywords(a=None, b=None, c=None, d=None):
    return a.v + b.v + len(c.v) + d.v[0]

def small_keywords(n):
    r = keywords(a=Box(n), b=Box(n + 1), c=Box(str(n)), d=Box([n, n]))
    gc.collect()
    return r

class Wide:
    def __init__(self, a, b, c, d):
        t = Box(a); u = Box(b); w = Box((t, u, c, d))
        self.total = w.v[0].v.v + w.v[1].v.v + len(w.v[2].v) + w.v[3].v[0]

def small_construct(n):
    r = Wide(Box(n), Box(n + 1), Box(str(n)), Box([n, n])).total
    gc.collect()
    return r

def small_operator(n):
    r = (Num(n) + Num(n + 1)).v
    gc.collect()
    return r

def small_raise(n):
    r = deep(n)
    gc.collect()
    if n >= 0:
        raise ValueError(r)
    return r

def smaller(n):
    r = small_call(n) + small_generator(n)
    gc.collect()
    return r

SMALL = (small_call, small_generator, small_bigint, small_keywords, small_construct, small_operator, smaller)

# --- callers with registers to spare ------------------------------------------
# Compiled code does not lend its windows: each caller is made anew for its
# callee (exec) and called a few times, so that it stays in the interpreter
# while its call site settles on the callee.

WIDE = """
def wide(n):
    t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
    r = callee(n)
    collect()               # what the callee left above its registers is a root again
    return r, len(t)

def wide_except(n):
    t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
    try:
        r = callee(n)
    except ValueError as e:
        collect()
        r = e.args[0] + 1000
    collect()
    return r, len(t)

def wide_twice(n):
    t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
    a = callee(n)
    collect()
    b = callee(n + 1)
    collect()
    return a, b, len(t)
"""

def callers(callee):
    names = {'callee': callee, 'collect': gc.collect}
    exec(WIDE, names)
    return names

def expected(g, n):
    if g is small_call: return n + len(str(n))
    if g is small_generator:
        return sum(i + len(str(i)) for i in range(n % 7 + 3))
    if g is small_bigint:
        return sum((v + n) << 70 for v in range(n % 5 + 4))
    if g is small_keywords: return 3 * n + 1 + len(str(n))
    if g is small_construct: return 3 * n + 1 + len(str(n))
    if g is small_operator: return 2 * n + 1
    return expected(small_call, n) + expected(small_generator, n)

def workload(repeats):
    for k in range(repeats):
        for g in SMALL:
            made = callers(g)
            for n in range(8):
                assert made['wide'](n) == (expected(g, n), 32), (g.__name__, n)
            for n in range(8):
                assert made['wide_twice'](n) == (expected(g, n), expected(g, n + 1), 32), (g.__name__, n)
        made = callers(small_raise)
        for n in range(8):
            assert made['wide_except'](n) == (expected(small_call, n) + 1000, 32), n
    return True

# The module's own frame as the caller: a wide expression, then small callees.
for n in range(8):
    t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
    r = small_call(n)
    gc.collect()
    assert r == expected(small_call, n) and len(t) == 32, n
    r = small_generator(n)
    gc.collect()
    assert r == expected(small_generator, n) and len(t) == 32, n
    r = small_bigint(n)
    gc.collect()
    assert r == expected(small_bigint, n) and len(t) == 32, n

# Frames whose registers start at their first slot: a class body's, and exec's.
class Body:
    total = 0
    for n in range(8):
        t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
        total += small_call(n) + len(t)
        gc.collect()
        total += small_generator(n)
        gc.collect()

assert Body.total == sum(expected(small_call, n) + 32 + expected(small_generator, n) for n in range(8))

LOOSE = """
total = 0
for n in range(8):
    t = [n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n, n]
    total += callee(n) + len(t)
    collect()
    total += callee(n + 1)
    collect()
"""

for g in (small_call, small_generator, small_operator):
    names = {'callee': g, 'collect': gc.collect}
    exec(LOOSE, names)
    assert names['total'] == sum(expected(g, n) + 32 + expected(g, n + 1) for n in range(8)), g.__name__

CHILD = '--child' in sys.argv
assert workload(3)

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and not CHILD:
    me = 'tests/722_gc_stack_roots.py'
    if os.path.exists(me):
        out = '722_gc_child.txt'
        for stress in ('', '1'):
            names = ['TINYPY_GC_EVACUATE=all', 'TINYPY_GC_VERIFY=1', 'TINYPY_GC_STACK=poison']
            if stress:
                names.append('TINYPY_GC_STRESS=' + stress)
            if sys.platform == 'win32':
                cmd = '"' + ''.join('set ' + name + '&& ' for name in names) + '"' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"'
            else:
                cmd = ' '.join(names) + ' "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1'
            code = os.system(cmd)
            with open(out, 'r') as f:
                report = f.read()
            os.remove(out)
            assert code == 0, report
print('ok')
