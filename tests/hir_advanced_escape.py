# Chained projections, materialization at escape, guarded frame locals,
# and negative cases where an observer forces ordinary allocation.

def hir_ea_chain(a, b):
    x, y = p, q = (a, b)
    return x, y, p, q


def hir_ea_chain_list(a, b, c):
    a, b, c = c, b, a = [a, b, c]
    return a, b, c


def hir_ea_sink(a, b):
    x, y = obj = [a, b]
    return obj, x, y


def hir_ea_sink_tuple(a, b):
    a, b = obj = (b, a)
    return obj, a, b


def hir_ea_local_return(a, b):
    obj = (a, b)
    x, y = obj
    return x


def hir_ea_local_kill(a, b):
    obj = [a, b]
    x, y = obj
    obj = None
    return x, y


def hir_ea_local_loop(a, b, n):
    for i in range(n):
        obj = [a, b]
        b, a = obj
        obj = None
    return a, b


def hir_ea_local_observer(a, b):
    obj = [a, b]
    x, y = obj
    return locals()['obj'], x, y


def hir_ea_local_escape_again(a, b):
    obj = (a, b)
    x, y = obj
    return obj


def hir_ea_local_width(a, b):
    obj = [a, b]
    x, y, z = obj
    return x


def hir_ea_local_call(a, b, callback):
    obj = [a, b]
    x, y = obj
    callback()
    obj = None
    return x


def hir_ea_observing_target(a, b, obj):
    obj.x, y = p, q = [a, b]
    return y, p, q


def hir_ea_reuse(a, b):
    x, y = p, q = (a, b)
    s, t = u, v = [q, p]
    return x, y, s, t, u, v


def hir_ea_partial_branch(flag, a, b):
    obj = [a, b]
    if flag is None:
        return obj
    x, y = obj
    return x


def hir_ea_partial_observer(flag, a, b, callback):
    obj = (a, b)
    if flag is None:
        callback()
        return obj
    x, y = obj
    return x


def hir_ea_partial_multiple(flag, a, b):
    obj = [a, b]
    x, y = obj
    if flag is None:
        return obj
    p, q = obj
    return p


def hir_ea_mixed_merge(flag, a, b, callback):
    obj = [a, b]
    if flag is None:
        callback()
    x, y = obj
    return x


class Token:
    pass


class Holder:
    pass


a, b, c = Token(), Token(), Token()
for i in range(100):
    r = hir_ea_chain(a, b)
    assert r[0] is a and r[1] is b and r[2] is a and r[3] is b
    assert hir_ea_chain_list(a, b, c) == (c, b, a)
    obj, x, y = hir_ea_sink(a, b)
    assert type(obj) is list and obj[0] is x and obj[1] is y
    obj.append(c)
    assert len(obj) == 3
    obj, x, y = hir_ea_sink_tuple(a, b)
    assert type(obj) is tuple and obj[0] is b and obj[1] is a and x is b and y is a
    assert hir_ea_local_return(a, b) is a
    assert hir_ea_local_kill(a, b) == (a, b)
    assert hir_ea_local_loop(a, b, 5) == (b, a)
    assert hir_ea_local_loop(a, b, 6) == (a, b)
    obj, x, y = hir_ea_local_observer(a, b)
    assert obj[0] is x and obj[1] is y
    assert hir_ea_local_escape_again(a, b) == (a, b)
    assert hir_ea_reuse(a, b) == (a, b, b, a, b, a)
    holder = Holder()
    assert hir_ea_observing_target(a, b, holder) == (b, a, b)
    assert holder.x is a
    assert hir_ea_local_call(a, b, lambda: None) is a
    assert hir_ea_partial_branch(None, a, b) == [a, b]
    assert hir_ea_partial_branch(False, a, b) is a
    assert hir_ea_partial_observer(None, a, b, lambda: None) == (a, b)
    assert hir_ea_partial_observer(False, a, b, lambda: None) is a
    assert hir_ea_partial_multiple(None, a, b) == [a, b]
    assert hir_ea_partial_multiple(False, a, b) is a
    assert hir_ea_mixed_merge(None, a, b, lambda: None) is a
    assert hir_ea_mixed_merge(False, a, b, lambda: None) is a

caught = False
try:
    hir_ea_local_width(a, b)
except ValueError:
    caught = True
assert caught
print('HIR advanced aggregate escape: ok')
