import gc


class Record:
    pass


# Include inline and grown shape storage, deleted slots and old-to-young edges.
records = []
for i in range(200):
    r = Record()
    r.a = "a-long-live-string-" + str(i)
    r.b = r.a.encode()
    r.c = [r.a]
    r.d = {r.a: r.b}
    r.e = Record()
    r.e.parent = r
    r.f = "deleted"
    del r.f
    records.append(r)
gc.collect()
for i in range(10):
    for r in records:
        r.e.young = ["young-live-string-" + str(i), r.b]
    if hasattr(gc, "collect_minor"):
        gc.collect_minor()
    else:
        gc.collect(0)
    for j in range(len(records)):
        r = records[j]
        assert r.c[0] == "a-long-live-string-" + str(j)
        assert r.d[r.a] == r.b
        assert r.e.parent is r
        assert r.e.young[0] == "young-live-string-" + str(i)
        assert r.e.young[1] == r.b
        assert not hasattr(r, "f")
gc.collect()
assert records[-1].b == b"a-long-live-string-199"
records = None
r = None
assert gc.collect() >= 0
