# Shared with CPython: try/else/finally, non-local exits and suspended cleanup.
import gc


def run(action, cleanup):
    log = []
    def body():
        try:
            log.append('try')
            if action == 'raise':
                raise ValueError('original')
            if action == 'return':
                return 1
        except ValueError:
            log.append('except')
            if cleanup == 'handler-raise':
                raise KeyError('handler')
            if cleanup == 'handler-return':
                return 2
        else:
            log.append('else')
            if cleanup == 'else-raise':
                raise KeyError('else')
            if cleanup == 'else-return':
                return 3
        finally:
            log.append('finally')
            if cleanup == 'return':
                return 4
            if cleanup == 'raise':
                raise TypeError('cleanup')
        log.append('after')
        return 5
    try:
        result = body()
    except (KeyError, TypeError) as exc:
        result = type(exc).__name__
    return result, log


assert run('normal', 'normal') == (5, ['try', 'else', 'finally', 'after'])
assert run('raise', 'normal') == (5, ['try', 'except', 'finally', 'after'])
assert run('return', 'normal') == (1, ['try', 'finally'])
assert run('raise', 'handler-return') == (2, ['try', 'except', 'finally'])
assert run('raise', 'handler-raise') == ('KeyError', ['try', 'except', 'finally'])
assert run('normal', 'else-return') == (3, ['try', 'else', 'finally'])
assert run('normal', 'else-raise') == ('KeyError', ['try', 'else', 'finally'])
assert run('return', 'return') == (4, ['try', 'finally'])
assert run('return', 'raise') == ('TypeError', ['try', 'finally'])
assert run('raise', 'return') == (4, ['try', 'except', 'finally'])


# Else exceptions escape the preceding handlers; bare except must also skip else.
log = []
try:
    try:
        log.append(1)
    except:
        log.append('wrong')
    else:
        log.append(2)
        raise ValueError('else')
    finally:
        log.append(3)
except ValueError:
    log.append(4)
assert log == [1, 2, 3, 4]


def unmatched(log):
    try:
        raise KeyError('original')
    except ValueError:
        log.append('wrong')
    finally:
        log.append('cleanup')


log = []
try:
    unmatched(log)
    assert False
except KeyError:
    pass
assert log == ['cleanup']


def bad_clause(log):
    try:
        raise ValueError('original')
    except missing_exception_class:
        pass
    finally:
        log.append('cleanup')


log = []
try:
    bad_clause(log)
    assert False
except NameError:
    pass
assert log == ['cleanup']


# A return expression is evaluated before cleanup, with its identity retained.
def returned_value(log):
    value = [1]
    try:
        return value
    finally:
        value.append(2)
        log.append(value)
        gc.collect()


log = []
value = returned_value(log)
assert value == [1, 2] and value is log[0]


def return_before_rebinding(value):
    try:
        return value
    finally:
        value = 'replaced'


assert return_before_rebinding(7) == 7


def return_none(log):
    try:
        return 7
    finally:
        log.append('none')
        return


log = []
assert return_none(log) is None and log == ['none']


def nested(log, fail):
    try:
        try:
            if fail:
                raise ValueError('nested')
            return 8
        finally:
            log.append('inner')
    finally:
        log.append('outer')


for fail in (False, True):
    log = []
    try:
        assert nested(log, fail) == 8
        assert not fail
    except ValueError:
        assert fail
    assert log == ['inner', 'outer']


# Cleanup runs for break/continue, while loop else depends on normal completion.
def loop_exits():
    log = []
    for i in range(5):
        try:
            if i == 1:
                continue
            if i == 3:
                break
            log.append(i)
        finally:
            log.append(('f', i))
    else:
        log.append('wrong')
    return log


assert loop_exits() == [0, ('f', 0), ('f', 1), 2, ('f', 2), ('f', 3)]


def overridden_return(breaking):
    log = []
    for i in range(3):
        try:
            return 100
        finally:
            log.append(i)
            if breaking:
                break
            continue
    else:
        log.append('else')
    return log


assert overridden_return(True) == [0]
assert overridden_return(False) == [0, 1, 2, 'else']


def cleanup_inner_loop():
    try:
        return 42
    finally:
        for i in range(3):
            if i == 1:
                continue
            break
        i = 0
        while i < 2:
            i += 1
            continue


assert cleanup_inner_loop() == 42


def override_exception():
    for i in range(2):
        try:
            raise ValueError('discarded')
        finally:
            if i == 0:
                continue
            break
    return 'ok'


assert override_exception() == 'ok'


# A handled exception remains available through nested handlers/calls in finally.
def reraise():
    raise


def saved_exception(original, log):
    try:
        raise original
    finally:
        try:
            raise KeyError('temporary')
        except KeyError:
            pass
        gc.collect()
        log.append('cleanup')
        reraise()


original = ValueError('saved')
log = []
try:
    saved_exception(original, log)
    assert False
except ValueError as exc:
    assert exc is original
assert log == ['cleanup']


def no_active_exception():
    try:
        return 1
    finally:
        raise


try:
    no_active_exception()
    assert False
except RuntimeError:
    pass


log = []
try:
    try:
        raise original
    finally:
        try:
            raise
        except ValueError as exc:
            assert exc is original
            log.append('nested catch')
except ValueError as exc:
    assert exc is original
assert log == ['nested catch']


def else_without_finally(log, fail):
    try:
        if fail:
            raise ValueError()
    except ValueError:
        log.append('except')
    else:
        log.append('else')


log = []
else_without_finally(log, False)
else_without_finally(log, True)
assert log == ['else', 'except']


# Finally is also entered on generator close/throw and can itself suspend.
def closing(log):
    try:
        yield 1
    finally:
        log.append('closed')


log = []
g = closing(log)
assert next(g) == 1
g.close()
assert log == ['closed']


def pending_return(log):
    try:
        return [7]
    finally:
        yield 'cleanup'
        gc.collect()
        log.append('resumed')


log = []
g = pending_return(log)
assert next(g) == 'cleanup'
gc.collect()
try:
    next(g)
    assert False
except StopIteration as exc:
    assert exc.value == [7]
assert log == ['resumed']


def pending_exception(original):
    try:
        raise original
    finally:
        yield 'cleanup'
        gc.collect()


original = ValueError('suspended')
g = pending_exception(original)
assert next(g) == 'cleanup'
gc.collect()
try:
    next(g)
    assert False
except ValueError as exc:
    assert exc is original


# Compound statements at module/class scope and single-line suites.
class FinallyClass:
    try:
        x = 1
    finally:
        y = 2
assert FinallyClass.x == 1 and FinallyClass.y == 2
log = []
try: log.append(1)
finally: log.append(2)
assert log == [1, 2]

for bad in (
    'try:\n    pass\n',
    'try:\n    pass\nelse:\n    pass\n',
    'try:\n    pass\nelse:\n    pass\nfinally:\n    pass\n',
    'try:\n    pass\nexcept:\n    pass\nexcept ValueError:\n    pass\n',
    'try:\n    pass\nfinally:\n    pass\nexcept:\n    pass\n',
    'def f():\n    try:\n        return 1\n    finally:\n        break\n',
):
    try:
        compile(bad, '<bad-finally>', 'exec')
        assert False, bad
    except SyntaxError:
        pass

print('try/else/finally: ok')
