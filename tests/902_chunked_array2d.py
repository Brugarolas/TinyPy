import array2d
from vmath import vec2i


default = 0
a = array2d.chunked_array2d(16, default, auto_add_chunk=False)
assert a.chunk_size == 16

a.add_chunk(vec2i(1, 1), 5.0)
a[vec2i(16, 16)] = 16
a[vec2i(17, 16)] = 15
assert a[vec2i(16, 16)] == 16
assert a[vec2i(17, 16)] == 15
assert a[vec2i(17, 20)] == default

a1, _ = a.world_to_chunk(vec2i(16, 16))

assert a.get_context(vec2i(1,1)) == 5.0
assert a.remove_chunk(a1)

# Inline and heap maps must retain values/contexts through GC, copying,
# tombstones, moves and reuse. Iteration keeps its original coordinate order.
import gc
for count in (0, 4, 256):
    a = array2d.chunked_array2d(2, None, auto_add_chunk=False)
    for i in range(count - 1, -1, -1):
        pos = vec2i(i, 0)
        a.add_chunk(pos, ["context", i])
        a[vec2i(pos.x * 2, 0)] = ["value", i]
    gc.collect()
    entries = list(a)
    assert len(entries) == count
    for i in range(count):
        assert entries[i][0] == vec2i(i, 0)
        assert entries[i][1] == ["context", i]
    b = a.copy()
    gc.collect()
    assert list(b) == entries
    for i in range(count):
        pos = vec2i(i, 0)
        world = vec2i(pos.x * 2, 0)
        assert b[world] == ["value", i]
        b[world] = ["copy", i]
        assert a[world] == ["value", i]
        assert a.remove_chunk(pos)
        assert not a.remove_chunk(pos)
        a.add_chunk(pos, ["new", i])
        assert a.move_chunk(pos, vec2i(-pos.x - 1, -1))
        assert a.get_context(vec2i(-pos.x - 1, -1)) == ["new", i]
        assert not a.move_chunk(pos, vec2i(-pos.x - 1, -1))
    a.clear()
    assert len(a) == 0
    a.add_chunk(vec2i(-1, -1), ["reused"])
    assert a.get_context(vec2i(-1, -1)) == ["reused"]
    del a
    gc.collect()
    assert list(b) == entries
