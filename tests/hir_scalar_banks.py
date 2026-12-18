# Scalar banks (hir_ea.c): inside a versioned range loop, a tuple or list
# bound to a local keeps its components in registers, without guards, and is
# materialized only where something can observe it. Every case must behave as
# if the object existed.

saved = None


def escape_rarely(n):
    global saved
    total = 0
    for i in range(n):
        p = (i, i + 1)
        if i & 3 == 0:
            saved = p
        total += p[0] + p[1]
    return total


def identity_kept(n):
    # The materialized tuple is the binding itself, not a copy.
    hits = 0
    for i in range(n):
        p = (i, -i)
        if i == 2:
            q = p
        if i == 2:
            hits += q is p
        hits += p[0] + p[1]
    return hits


def list_stores(n):
    total = 0
    for i in range(n):
        p = [i, 1]
        p[0] = i + 2
        p[-1] = 3
        total += p[0] + p[1]
    return total


def list_alias(n):
    total = 0
    for i in range(n):
        p = [i, 1]
        q = p
        q[0] = 5
        total += p[0] + p[1]
    return total


def list_returned(n):
    for i in range(n):
        p = [i, 0]
        p[1] = i * 2
        if i == n - 1:
            return p


def tuple_returned(n):
    for i in range(n):
        p = (i, i * i)
        if p[1] > 10:
            return p


def deleted(n):
    x = 0
    for i in range(n):
        p = (i, 1)
        x += p[0]
        del p
    return x


def wide(n):
    total = 0
    for i in range(n):
        p = (i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7)
        total += p[-1] - p[-8] + p[3]
    return total


def out_of_range(n):
    for i in range(n):
        p = (i, i + 1)
        try_it = p[0] + p[1]
        if i == 1:
            return p[5]
    return try_it


def read_after_loop(n):
    for i in range(n):
        p = (i, i + 1)
        t = p[0] + p[1]
    return p, t


def carried(n):
    p = (0, 0)
    total = 0
    for i in range(n):
        total += p[0] + p[1]
        p = (i, i * 2)
    return total


def seen_by_locals(n):
    found = None
    for i in range(n):
        p = (i, i + 1)
        if i == 2:
            found = locals()['p']
        x = p[0] + p[1]
    return found, x


def rebound_by_exec(n):
    total = 0
    for i in range(n):
        p = (i, 1)
        exec('p = (100, 100)')
        total += p[0] + p[1]
    return total


def mixed_types(n):
    out = []
    for i in range(n):
        p = (i, 'x', None, i * 0.5)
        out.append(p[1] * p[0])
        if p[2] is None:
            out.append(p[3])
    return out


def nested_loops(n):
    total = 0
    for i in range(n):
        for j in range(n):
            p = (i, j)
            total += p[0] * p[1]
    return total


assert escape_rarely(9) == 81
assert saved == (8, 9)
assert identity_kept(5) == 1
assert list_stores(4) == 26
assert list_alias(3) == 18
assert list_returned(4) == [3, 6]
assert tuple_returned(10) == (4, 16)
assert deleted(4) == 6
assert wide(3) == 33
try:
    out_of_range(3)
    raise AssertionError('IndexError expected')
except IndexError:
    pass
assert read_after_loop(3) == ((2, 3), 5)
assert carried(4) == 0 + 0 + 3 + 6
assert seen_by_locals(4) == ((2, 3), 7)
assert rebound_by_exec(3) == 600  # TinyPy's exec rebinds the caller's locals
assert mixed_types(3) == ['', 0.0, 'x', 0.5, 'xx', 1.0]
assert nested_loops(3) == 9

# Virtual across calls: whatever inspects the frame during a call sees the
# real binding (RegVM__force_frame), and the loop continues generically.
def callee_plain(x):
    return x


def survives_calls(n):
    out = []
    total = 0
    for i in range(n):
        p = (i, i + 1)
        total += p[0] * p[1]
        out.append(callee_plain(total))
    return out[-1], len(out)


def seen_by_locals_call(n):
    out = []
    for i in range(n):
        p = (i, i + 1)
        out.append(locals()['p'])
        out.append(p[0] + p[1])
    return out


def rebound_by_exec_call(n):
    total = 0
    for i in range(n):
        p = (i, 1)
        callee_plain(0)
        exec('p = (100, 100)')
        total += p[0] + p[1]
    return total


def read_by_eval(n):
    out = []
    for i in range(n):
        p = (i, -i)
        out.append(eval('p'))
        out.append(p[0] - p[1])
    return out


def list_seen_by_locals(n):
    out = []
    for i in range(n):
        p = [i, 0]
        p[1] = i * 2
        callee_plain(p[0])
        if i == 2:
            q = locals()['p']
            q[0] = 99
        out.append(p[0] + p[1])
    return out


def raises_in_loop(n):
    total = 0
    for i in range(n):
        p = (i, i)
        if i == 3:
            int('x')
        total += p[0]
    return total


def recursive_loop(n, depth):
    total = 0
    for i in range(n):
        p = (i, depth)
        if depth:
            total += recursive_loop(2, depth - 1)
        total += p[0] + p[1]
    return total


assert survives_calls(5) == (40, 5)
assert seen_by_locals_call(3) == [(0, 1), 1, (1, 2), 3, (2, 3), 5]
assert rebound_by_exec_call(3) == 600  # TinyPy's exec rebinds the caller's locals
assert read_by_eval(3) == [(0, 0), 0, (1, -1), 2, (2, -2), 4]
assert list_seen_by_locals(4) == [0, 3, 99 + 4, 3 + 6]
try:
    raises_in_loop(5)
    raise AssertionError('ValueError expected')
except ValueError:
    pass
assert recursive_loop(3, 2) == 24

# Tracing started by a call inside the loop: the loop leaves its fast copy.
try:
    import tinypy
    profiling = hasattr(tinypy, 'profiler_begin')
except ImportError:
    profiling = False
if profiling:
    def traced_midway(n):
        total = 0
        for i in range(n):
            p = (i, 2)
            if i == 1:
                tinypy.profiler_begin()
            total += p[0] * p[1]
        tinypy.profiler_end()
        return total
    assert traced_midway(5) == 20

# A GC debug callback installed by a call inside the loop.
import gc
def gc_callback_midway(n):
    total = 0
    for i in range(n):
        p = (i, 1)
        if i == 2:
            gc.setup_debug_callback(lambda phase, info: None)
        total += p[0] + p[1]
    gc.setup_debug_callback(None)
    return total
assert gc_callback_midway(5) == 15

# A tuple carried over from before the loop (a tuple local guard at entry).
def carried(start, n):
    pos = start
    for i in range(n):
        pos = (pos[0] + 1, pos[1] + i)
    return pos


def carried_escape(n):
    pos = (0, 0.5)
    seen = []
    for i in range(n):
        if i == 1:
            seen.append(pos)
        pos = (pos[0] + i, pos[1] * 2)
    return pos, seen


def carried_nested(n):
    acc = (0, 0)
    for i in range(n):
        for j in range(n):
            acc = (acc[0] + i, acc[1] + j * i)
    return acc


def carried_calls(n):
    pos = (1, 1)
    out = []
    for i in range(n):
        out.append(callee_plain(pos[0]))
        pos = (pos[1], pos[0] + pos[1])
    return pos, out


origin = (3, 4)
assert carried(origin, 0) is origin
assert carried(origin, 4) == (7, 10)
assert carried((0.5, 1), 2) == (2.5, 2)
assert carried([5, 6], 3) == (8, 9)            # a list: the generic copy
try:
    carried((1, 'a'), 2)                        # not numbers: the generic copy raises
    raise AssertionError('TypeError expected')
except TypeError:
    pass
try:
    carried((1, 2, 3), 1)
except Exception:
    raise AssertionError('a wider tuple still has [0] and [1]')
assert carried((1, 2, 3), 1) == (2, 2)
assert carried_escape(4) == ((6, 8.0), [(0, 1.0)])
assert carried_nested(3) == (9, 9)
assert carried_calls(5) == ((8, 13), [1, 1, 2, 3, 5])

# A replaced tuple.__getitem__ must be called, and the fast copy must not run.
def projected(n):
    total = 0
    for i in range(n):
        p = (i, 2)
        total += p[0] * p[1]
    return total

assert projected(3) == 6
original = tuple.__getitem__
tuple.__getitem__ = lambda self, k: 100
patched = projected(3)
tuple.__getitem__ = original
assert patched == 30000, patched
assert projected(3) == 6

# Replaced in the middle of the loop, by a call.
def patch():
    tuple.__getitem__ = lambda self, k: 7

def patched_midway(n):
    total = 0
    for i in range(n):
        p = (i, 1)
        if i == 1:
            patch()
        total += p[0]
    return total

result = patched_midway(3)
tuple.__getitem__ = original
assert result == 0 + 7 + 7, result

# Python code at GC safepoints (a debug callback) disables the fast copy.
import gc
calls = []
gc.setup_debug_callback(lambda phase, info: calls.append(phase))
assert escape_rarely(9) == 81 and saved == (8, 9)
gc.setup_debug_callback(None)
assert escape_rarely(9) == 81

# A binding after the loop: SCCP's entry state must initialize every part of
# the local facts and records (the third one once held stack garbage).
def binding_after_loop(n):
    total = 0
    for i in range(n):
        total += i
    q = ((1, 2), (3, 4))
    return total + q[0][1]

assert binding_after_loop(3) == 5
