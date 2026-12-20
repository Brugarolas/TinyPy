# Warm loops within protected regions and cleanup, then change the exit path.
def guarded(n, fail, early, log):
    value = 0
    try:
        for i in range(n):
            value += i
            if i == fail:
                raise ValueError('hot')
            if i == early:
                return value
    except ValueError:
        log.append('except')
        value = -1
    else:
        log.append('else')
    finally:
        log.append('finally')
        for j in range(200):
            value += j
    return value


for _ in range(12):
    log = []
    assert guarded(600, -1, -1, log) == 179700 + 19900
    assert log == ['else', 'finally']
for _ in range(6):
    log = []
    assert guarded(600, 400, -1, log) == 19899
    assert log == ['except', 'finally']
    log = []
    assert guarded(600, -1, 400, log) == 80200
    assert log == ['finally']


def override(n, failing):
    value = 0
    try:
        for i in range(n):
            value += i
        if failing:
            raise KeyError('discarded')
        return value
    finally:
        for j in range(200):
            value += j
        return value


for _ in range(12):
    assert override(600, False) == 179700 + 19900
assert override(600, True) == 179700 + 19900


def cleanup_call(log, fail):
    log.append('cleanup')
    if fail:
        raise ValueError('cleanup')


def pending_value(n, log, fail):
    try:
        value = 0
        for i in range(n):
            value += i
        return value
    finally:
        cleanup_call(log, fail)


log = []
for _ in range(12):
    assert pending_value(600, log, False) == 179700
try:
    pending_value(600, log, True)
    assert False
except ValueError as exc:
    assert str(exc) == 'cleanup'
assert log == ['cleanup'] * 13

print('hot finally: ok')
