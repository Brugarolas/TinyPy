# Sticky Immix young copying (heap.c): collections move the young survivors out
# of the blocks allocated since the previous collection. Everything that refers
# to a moved young object must follow it: locals, old objects that store it
# (remembered set), rescanned old objects (module globals), untracked old
# objects, iterators; observed identities never change. When os is available
# the workload also runs in a child with TINYPY_GC_YOUNG_COPY=all (every
# collection copies every movable young survivor and poisons the old copies),
# TINYPY_GC_VERIFY=1 and TINYPY_GC_STRESS=64.
import gc
import sys

class Node:
    def __init__(self, v):
        self.v = v
        self.next = None

def churn(n):
    # Mostly garbage: few young objects survive, so copying them pays.
    keep = []
    for i in range(n):
        x = [Node(i), (i, i + 1)]
        if i % 100 == 0:
            keep.append(x)
    return keep

survivors_in_globals = None

def workload():
    global survivors_in_globals
    old_list = []
    old_holder = Node(-1)
    gc.collect()                        # both are old from now on

    for rnd in range(3):
        young = churn(20000)
        old_list.append(Node(rnd))      # old -> young via the remembered set
        old_holder.next = Node(rnd + 100)
        survivors_in_globals = [Node(rnd + 200)]   # module namespace: rescanned
        gc.collect_minor()
        for j, x in enumerate(young):
            n, t = x
            assert n.v == j * 100 and t == (j * 100, j * 100 + 1)
        assert old_list[-1].v == rnd
        assert old_holder.next.v == rnd + 100
        assert survivors_in_globals[0].v == rnd + 200

    # Young chains and containers survive a copy intact.
    head = None
    for i in range(2000):
        n = Node(i)
        n.next = head
        head = n
    table = {i: Node(i) for i in range(1000)}
    nested = [(Node(i), [Node(i + 1)], {'k': Node(i + 2)}) for i in range(300)]
    churn(5000)
    gc.collect_minor()
    n, count = head, 1999
    while n is not None:
        assert n.v == count
        n, count = n.next, count - 1
    assert count == -1
    for i in range(1000):
        assert table[i].v == i
    for i in range(300):
        a, l, d = nested[i]
        assert a.v == i and l[0].v == i + 1 and d['k'].v == i + 2

    # Observed identities never change; such objects stay where they are.
    objs = [Node(i) for i in range(500)]
    ids = [id(o) for o in objs]
    by_identity = {o: o.v for o in objs}
    churn(5000)
    gc.collect_minor()
    for i, o in enumerate(objs):
        assert id(o) == ids[i] and by_identity[o] == i

    # Iterators over young containers keep raw pointers into them.
    lst = [Node(i) for i in range(1000)]
    tup = tuple(lst)
    dct = {i: lst[i] for i in range(1000)}
    it_l, it_t, it_d = iter(lst), iter(tup), iter(dct.items())
    for i in range(1000):
        if i % 250 == 0:
            churn(3000)
            gc.collect_minor()
        a, b, kc = next(it_l), next(it_t), next(it_d)
        assert a.v == i and b.v == i and kc[0] == i and kc[1].v == i

    # An untracked old object's references follow a moved young object.
    if hasattr(gc, 'untrack'):
        holder = Node(-2)
        gc.collect()
        gc.untrack(holder)
        child = Node(42)
        holder.next = child
        churn(3000)
        gc.collect_minor()
        assert holder.next is child and holder.next.v == 42
        gc.track(holder)
    return True

assert workload()

# In the default mode, a churning workload copies its few young survivors.
stats = gc.stats()
assert stats['young_copied'] > 0, stats

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and '--child' not in sys.argv:
    me = 'tests/719_gc_young_copy.py'
    if os.path.exists(me):
        out = '719_gc_child.txt'
        if sys.platform == 'win32':
            cmd = ('"set TINYPY_GC_YOUNG_COPY=all&& set TINYPY_GC_VERIFY=1&& set TINYPY_GC_STRESS=64&& "' +
                   sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"')
        else:
            cmd = ('TINYPY_GC_YOUNG_COPY=all TINYPY_GC_VERIFY=1 TINYPY_GC_STRESS=64 "' + sys.executable +
                   '" ' + me + ' --child > ' + out + ' 2>&1')
        code = os.system(cmd)
        with open(out, 'r') as f:
            report = f.read()
        os.remove(out)
        assert code == 0, report
print('ok')
