# Sticky Immix generations: old objects written with young references (from
# the interpreter, native JIT code and inlined callees) keep them alive across
# minor collections. When os is available the workload also re-runs in a child
# with TINYPY_GC_VERIFY=1 (every minor collection checks that each reachable
# object was marked) and TINYPY_GC_STRESS=64 (a collection every 64
# allocations), which catches a missing write barrier immediately.
import gc
import sys

class Box:
    def __init__(self, v):
        self.v = v

class Holder:
    def __init__(self):
        self.x = None
        self.y = None

def put_attr(o, v):
    o.x = v

def put_item(l, i, v):
    l[i] = v

def make_gen(n):
    for i in range(n):
        b = Box(i)        # young object alive across a suspension
        yield b.v

def workload(rounds):
    # Long-lived containers: old after the first collections.
    old_list = [None] * 64
    old_dict = {}
    holder = Holder()
    gc.collect()
    gc.collect_minor()
    for r in range(rounds):
        for i in range(3000):
            old_list[i % 64] = Box(i)            # list store (JIT native path)
            old_dict[i % 50] = Box(i + 1)         # dict store
            holder.x = Box(i + 2)                 # attribute store (JIT native path)
            put_attr(holder, Box(i + 3))          # inlined attribute store
            put_item(old_list, (i + 7) % 64, Box(i + 4))  # inlined list store
            if i % 997 == 0:
                gc.collect_minor()
        # Every reference written above must still be intact.
        for i in range(64):
            b = old_list[i]
            assert b is None or type(b) is Box
        for k, b in old_dict.items():
            assert type(b) is Box and b.v % 50 == (k + 1) % 50
        assert type(holder.x) is Box and holder.x.v == 2999 + 3
        # Comprehensions that span collections (LIST_APPEND / DICT_ADD).
        big = [Box(i) for i in range(5000)]
        table = {i: Box(i) for i in range(5000)}
        gc.collect_minor()
        for i in range(5000):
            assert big[i].v == i and table[i].v == i
        # Generators are rescanned while old.
        g = make_gen(4000)
        total = 0
        for v in g:
            total += v
            if v % 1000 == 0:
                gc.collect_minor()
        assert total == 4000 * 3999 // 2
        # A closure snapshot and an exception holding young objects.
        def outer(n):
            data = [Box(i) for i in range(n)]
            def inner():
                return sum([b.v for b in data])
            return inner
        f = outer(300)
        gc.collect_minor()
        assert f() == 300 * 299 // 2
        try:
            raise ValueError(Box(42))
        except ValueError as e:
            err = e
        gc.collect_minor()
        assert err.args[0].v == 42
        # Old object attributes and list grown while old.
        holder.y = [Box(i) for i in range(10)]
        for i in range(2000):
            holder.y.append(Box(i))
        gc.collect_minor()
        assert len(holder.y) == 2010 and holder.y[-1].v == 1999
    gc.collect()
    return True

assert workload(2)

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and '--child' not in sys.argv:
    me = 'tests/717_gc_generational.py'
    if os.path.exists(me):
        out = '717_gc_child.txt'
        if sys.platform == 'win32':
            cmd = ('"set TINYPY_GC_VERIFY=1&& set TINYPY_GC_STRESS=64&& "' + sys.executable +
                   '" ' + me + ' --child > ' + out + ' 2>&1"')
        else:
            cmd = ('TINYPY_GC_VERIFY=1 TINYPY_GC_STRESS=64 "' + sys.executable + '" ' + me +
                   ' --child > ' + out + ' 2>&1')
        code = os.system(cmd)
        with open(out, 'r') as f:
            report = f.read()
        os.remove(out)
        assert code == 0, report
print('ok')
