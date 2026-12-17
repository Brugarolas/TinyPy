# Immix evacuation (heap.c): major collections move objects out of sparse
# blocks. Everything that refers to a moved object must follow it: traced
# references, iterators' internal pointers, untracked objects' references;
# objects whose address was exposed (id(), hash(), pickle) never move. When os
# is available the workload also runs in a child with TINYPY_GC_EVACUATE=all
# (every collection is major and moves every movable object, poisoning the old
# copies), TINYPY_GC_VERIFY=1 and TINYPY_GC_STRESS=256.
import gc
import sys
import tinypy

class B:
    def __init__(self, v):
        self.v = v
        self.next = None

def sparse(n, keep_every):
    data = [B(i) for i in range(n)]
    return data[::keep_every]

# The stressed child (every collection major, verified) runs a smaller heap, as
# does any run under TINYPY_GC_STRESS (tiny threshold): its cost is quadratic.
SCALE = 10 if '--child' in sys.argv or gc.stats()['threshold'] < 20000 else 1

def workload():
    # Fragment the heap (every block keeps a live object: only moving objects
    # gives blocks back), then let two majors notice and compact it. Instances
    # are sized to their attributes (88 bytes here), so keeping one in eight
    # leaves most 128-byte lines empty: only blocks at least half empty move.
    keep = sparse(200000 // SCALE, 8)
    before = tinypy.memory_usage()
    moved = gc.stats()['evacuated_objects']
    gc.collect()
    gc.collect()
    after = tinypy.memory_usage()
    assert gc.stats()['evacuated_objects'] > moved
    for i, b in enumerate(keep):
        assert b.v == i * 8, (i, b.v)
    # Under TINYPY_GC_STRESS (tiny threshold) the heap is already compacted;
    # with every collection moving everything, the block that receives the
    # last copies makes the committed size vary by a block or two.
    stressed = gc.stats()['threshold'] < 20000
    assert after < before or (stressed and after <= before + 2 * 32768), (before, after)

    # Linked objects and containers survive moves intact.
    head = None
    for i in range(3000):
        n = B(i)
        n.next = head
        head = n
    table = {i: B(i) for i in range(2000)}
    nested = [(B(i), [B(i + 1)], {'k': B(i + 2)}) for i in range(500)]
    junk = sparse(50000 // SCALE, 50)
    junk = None
    gc.collect()
    gc.collect()
    n, count = head, 2999
    while n is not None:
        assert n.v == count
        n, count = n.next, count - 1
    assert count == -1
    for i in range(2000):
        assert table[i].v == i
    for i in range(500):
        a, l, d = nested[i]
        assert a.v == i and l[0].v == i + 1 and d['k'].v == i + 2

    # Identity never changes once observed; object keys keep working.
    objs = [B(i) for i in range(1000)]
    ids = [id(o) for o in objs]
    by_identity = {}
    for o in objs:
        by_identity[o] = o.v
    junk = sparse(50000 // SCALE, 50)
    junk = None
    gc.collect()
    gc.collect()
    for i, o in enumerate(objs):
        assert id(o) == ids[i]
        assert by_identity[o] == i

    # Iterators keep raw pointers into their containers.
    lst = [B(i) for i in range(3000)]
    tup = tuple(lst)
    dct = {i: lst[i] for i in range(3000)}
    it_l, it_t, it_d = iter(lst), iter(tup), iter(dct.items())
    total = 0
    for i in range(3000):
        if i % 500 == 0:
            junk = sparse(20000 // SCALE, 40)
            junk = None
            gc.collect()
        a, b, kc = next(it_l), next(it_t), next(it_d)
        k, c = kc
        assert a.v == i and b.v == i and k == i and c.v == i
        total += a.v
    assert total == 3000 * 2999 // 2

    # References held by an untracked object follow moved objects.
    if hasattr(gc, 'untrack'):
        holder = B(-1)
        child = B(42)
        holder.next = child
        gc.untrack(holder)
        gc.collect()
        gc.collect()
        assert holder.next.v == 42
        gc.track(holder)
    return True

assert workload()

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and '--child' not in sys.argv:
    me = 'tests/718_gc_evacuation.py'
    if os.path.exists(me):
        out = '718_gc_child.txt'
        env = 'TINYPY_GC_EVACUATE=all TINYPY_GC_VERIFY=1 TINYPY_GC_STRESS=256'
        if sys.platform == 'win32':
            cmd = ('"set TINYPY_GC_EVACUATE=all&& set TINYPY_GC_VERIFY=1&& set TINYPY_GC_STRESS=256&& "' +
                   sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"')
        else:
            cmd = env + ' "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1'
        code = os.system(cmd)
        with open(out, 'r') as f:
            report = f.read()
        os.remove(out)
        assert code == 0, report
print('ok')
