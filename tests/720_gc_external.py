# Byte-based GC pacing (heap.c): the buffers of lists and dicts live outside the
# heap, but their growth counts toward the next collection, and the buffers of
# promoted containers toward the next major one. A loop that builds big
# temporary containers out of very few heap objects must still collect, or its
# memory would grow without bound between collections.
import gc

before = gc.stats()
for i in range(60):
    x = [0] * 500000            # an 8 MB buffer behind one small list object
    d = {j: j for j in range(5000)}
after = gc.stats()

minors = after['minor_collections'] - before['minor_collections']
majors = after['major_collections'] - before['major_collections']
# 60 * 8 MB of buffers: far beyond the young threshold many times over.
assert minors + majors >= 10, (minors, majors)
# Each collection sees the newest list alive and promotes it; it dies old, so
# only majors reclaim it: they must be paced by those buffers too.
assert majors >= 3, (minors, majors)
assert len(x) == 500000 and d[4999] == 4999
print('ok')
