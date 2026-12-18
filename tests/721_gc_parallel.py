# Parallel marking (heap.c): GC worker threads share a marking pass, handing
# each other objects and index ranges of big containers (lists, dicts, tuples),
# and copy evacuated objects concurrently (a busy state in the header, then
# forwarding). Every reachable object must survive, every reference to a moved
# object must follow it, and the generational state (remembered set, rescanned
# objects) must be the same as after a serial pass. When os is available the
# workload also runs in children with TINYPY_GC_THREADS=4 and
# TINYPY_GC_PARALLEL=eager (every marking pass goes parallel), verified, with
# every collection moving every movable object, or every young survivor.
import gc
import sys
import tinypy

# Under TINYPY_GC_STRESS (tiny threshold, a collection every few allocations)
# a smaller heap: its cost is quadratic. Its containers still exceed two
# range chunks (4096 references), so they are split.
N = 6000 if gc.stats()['threshold'] < 20000 else 60000

class Node:
    def __init__(self, v):
        self.v = v
        self.next = None
        self.items = None

def build():
    big = [Node(i) for i in range(N)]              # scanned in ranges
    for i in range(0, N, 3):
        big[i].items = [Node(-i), (i, Node(i + 1))]
    table = {i: Node(i) for i in range(N * 2 // 3)}
    tup = tuple([Node(i) for i in range(N // 2)])
    head = None
    for i in range(N // 3):                         # a chain: one marker at a time
        n = Node(i)
        n.next = head
        head = n
    return big, table, tup, head

def check(big, table, tup, head):
    for i in range(N):
        b = big[i]
        assert b.v == i, (i, b.v)
        if i % 3 == 0:
            a, t = b.items
            assert a.v == -i and t[0] == i and t[1].v == i + 1
    for i in range(N * 2 // 3):
        assert table[i].v == i
    for i in range(N // 2):
        assert tup[i].v == i
    n, count = head, N // 3 - 1
    while n is not None:
        assert n.v == count
        n, count = n.next, count - 1
    assert count == -1

def churn(n):
    keep = []
    for i in range(n):
        x = Node(i)
        if i % 50 == 0:
            keep.append(x)
    return keep

def workload():
    data = build()
    gc.collect()
    gc.collect()
    check(*data)

    # Old objects (a big list) store young ones: the remembered set seeds a
    # minor collection, split between markers.
    big = data[0]
    for i in range(0, N, 7):
        big[i].next = Node(i * 2)
    kept = churn(N // 3)
    gc.collect_minor()
    check(*data)
    for i in range(0, N, 7):
        assert big[i].next.v == i * 2
    for j, x in enumerate(kept):
        assert x.v == j * 50

    # Observed identities never change.
    ids = [id(big[i]) for i in range(0, N, 1000)]
    gc.collect()
    assert ids == [id(big[i]) for i in range(0, N, 1000)]

    # Iterators keep raw pointers into big containers.
    it_l, it_t, it_d = iter(big), iter(data[2]), iter(data[1].items())
    for i in range(N // 2):
        if i % (N // 6) == 0:
            churn(5000)
            gc.collect()
        a, b, kv = next(it_l), next(it_t), next(it_d)
        assert a.v == i and b.v == i and kv[0] == i and kv[1].v == i

    # An untracked object's references follow moved objects (they do not keep
    # them alive: the child is also a local).
    if hasattr(gc, 'untrack'):
        holder = Node(-1)
        child = Node(42)
        holder.next = child
        gc.untrack(holder)
        gc.collect()
        assert holder.next is child and holder.next.v == 42
        gc.track(holder)
    check(*data)
    return True

assert workload()

if '--child' in sys.argv and tinypy.configmacros['TINYPY_GC_PARALLEL']:
    assert gc.stats()['parallel_marks'] > 0, gc.stats()

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and '--child' not in sys.argv:
    me = 'tests/721_gc_parallel.py'
    if os.path.exists(me):
        modes = ['TINYPY_GC_EVACUATE=all', 'TINYPY_GC_YOUNG_COPY=all']
        for mode in modes:
            env = ['TINYPY_GC_THREADS=4', 'TINYPY_GC_PARALLEL=eager', 'TINYPY_GC_VERIFY=1', mode]
            out = '721_gc_child.txt'
            if sys.platform == 'win32':
                sets = ''.join(['set ' + e + '&& ' for e in env])
                cmd = '"' + sets + '"' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"'
            else:
                cmd = ' '.join(env) + ' "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1'
            code = os.system(cmd)
            with open(out, 'r') as f:
                report = f.read()
            os.remove(out)
            assert code == 0, (mode, report)
print('ok')
