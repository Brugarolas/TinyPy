# Global scalar dead stores and guarded local truth propagation.

def frame_lines():
    x = 1
    y = 2
    x = 3
    return x, y


def frame_branch():
    x = 1
    if True:
        x = 2
    else:
        x = 3
    return x


def frame_diamond(flag):
    x = 1
    if flag is None:
        x = 2
    else:
        x = 3
    return x


def frame_partial(flag):
    x = 1
    if flag is None:
        x = 2
    return x


def frame_merge(flag):
    if flag:
        x = 7
    else:
        x = 8
    return not x


def frame_mixed(flag):
    if flag:
        x = 0
    else:
        x = 8
    return not x


def frame_truth():
    x = 1
    return not x


def frame_live(callback):
    x = 1
    callback(x)
    x = 2
    return x


def frame_alias(x):
    y, x = x, 1
    x = 2
    return y, x


def frame_exception():
    x = 1
    try:
        1 // 0
        x = 2
    except ZeroDivisionError:
        return x
    return x


def frame_yield():
    x = 1
    yield x
    x = 2
    yield x


def frame_loop(n):
    x = 0
    for i in range(n):
        x = 1
        x = 2
    return x


seen = []
for i in range(100):
    assert frame_lines() == (3, 2)
    assert frame_branch() == 2
    assert frame_diamond(None) == 2
    assert frame_diamond(7) == 3
    assert frame_partial(None) == 2
    assert frame_partial(7) == 1
    assert frame_merge(True) is False
    assert frame_merge(False) is False
    assert frame_mixed(True) is True
    assert frame_mixed(False) is False
    assert frame_truth() is False
    assert frame_live(seen.append) == 2
    assert frame_alias(99) == (99, 2)
    assert frame_exception() == 1
    g = frame_yield()
    assert next(g) == 1
    assert next(g) == 2
    assert frame_loop(0) == 0
    assert frame_loop(3) == 2
assert seen == [1] * 100
print('HIR global frame optimization: ok')
