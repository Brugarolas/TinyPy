# How much may be promoted before the next major collection (heap.c,
# ManagedHeap__collect_hint). While majors find nothing dead the budget grows
# to four times what the last one left alive: a bet that what gets promoted
# stays. A program that then changes what it does loses the bet: everything
# it promotes is garbage only a major reclaims. The bet is made up to
# TINYPY_GC_MAJOR_GROWTH_LIMIT bytes (64 MB); above them the budget is what
# the last major left alive. Both sides are seen here: with the limit as it
# comes (above what is alive), and in a child with a limit of 8 MB (below).
import gc
import sys

stats = gc.stats()
if stats['threshold'] < 20000:
    # A stress mode paces every collection its own way: nothing to see here.
    print('ok')
    raise SystemExit

MB = 1 << 20
CHILD = '--child' in sys.argv
LIMIT = (8 if CHILD else 64) * MB


class Node:
    def __init__(self, left, right):
        self.left = left
        self.right = right


def make(depth):
    if depth == 0:
        return Node(None, None)
    return Node(make(depth - 1), make(depth - 1))


# A structure that stays: two automatic majors find nothing dead while it is
# built, which is what takes the growth to four.
majors = stats['major_collections']
keep = []
while gc.stats()['major_collections'] < majors + 2:
    keep.append(make(11))
    assert len(keep) < 400, gc.stats()
alive = gc.stats()['live_bytes']
# Some 38 MB (27 in the child, whose second major comes sooner): or this test
# has nothing to show.
if CHILD:
    assert alive > LIMIT + 12 * MB, alive
else:
    assert 8 * MB < alive < LIMIT - 20 * MB, alive
budget = max(alive, LIMIT)

# Now trees that die as soon as they are built, each too big for a minor to
# find it dead: most of it is promoted (8 MB a tree). Without the limit
# 4 * alive bytes of them pile up before a major looks.
worst = 0
majors = gc.stats()['major_collections']
first = 0
for i in range(16):
    make(16)
    now = gc.stats()
    if now['promoted_bytes'] > worst:
        worst = now['promoted_bytes']
    if not first and now['major_collections'] > majors:
        first = i + 1
assert first, (worst, alive, gc.stats())
# The major is started by the first collection that finds the budget spent,
# and it is looked at here once a tree: the most seen is within a tree of the
# budget, above or below.
assert worst < budget + 16 * MB, (worst, alive, first)
assert worst > budget - 10 * MB, (worst, alive, first)
assert len(keep) > 10

try:
    import os
except ImportError:
    os = None

if os is not None and sys.executable != '' and not CHILD:
    me = 'tests/724_gc_major_budget.py'
    if os.path.exists(me):
        out = '724_gc_child.txt'
        name = 'TINYPY_GC_MAJOR_GROWTH_LIMIT=8'
        if sys.platform == 'win32':
            cmd = '"set ' + name + '&& "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1"'
        else:
            cmd = name + ' "' + sys.executable + '" ' + me + ' --child > ' + out + ' 2>&1'
        code = os.system(cmd)
        with open(out, 'r') as f:
            report = f.read()
        os.remove(out)
        assert code == 0, report
print('ok')
