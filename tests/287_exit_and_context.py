"""SystemExit (exit, quit, sys.exit) and the exception being handled (__context__, bare raise) across frames, generators and deep stacks."""

EXPECTED = {
    'exit_forms': "[(None, (), ''), (3, (3,), '3'), ('msg', ('msg',), 'msg'), (None, (), ''), ((1, 2), (1, 2)), (None, ()), 7, 7, (None, False, True)]",
    'exit_cleanup': "['finally', 2, 'SystemExit']",
    'context_plain': 'None',
    'context_nested': "('KeyError', None)",
    'context_after_handler': 'None',
    'context_return_in_handler': "(None, 'ValueError')",
    'context_called_from_handler': 'KeyError',
    'context_generator': '(None, None)',
    'context_deep': "(None, 'KeyError')",
    'bare_raise': '[\'No active exception to reraise\', \'No active exception to reraise\', "KeyError(\'k\')", (None, None, None)]',
    'with_context': 'None',
    'finally_context': 'None',
    'async_context': '[1, None]',
    'stop_iteration_deep': '[1, None]',
}

import sys

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

def ctx_name(e):
    c = e.__context__
    return type(c).__name__ if c is not None else None

def exit_forms():
    out = []
    for arg in [(), (3,), ('msg',), (None,)]:
        try:
            sys.exit(*arg)
        except SystemExit as e:
            out.append((e.code, e.args, str(e)))
    try:
        raise SystemExit(1, 2)
    except SystemExit as e:
        out.append((e.code, e.args))
    try:
        raise SystemExit
    except SystemExit as e:
        out.append((e.code, e.args))
    for fn in (exit, quit):
        try:
            fn(7)
        except SystemExit as e:
            out.append(e.code)
    try:
        exit()
    except SystemExit as e:
        out.append((e.code, isinstance(e, Exception), isinstance(e, BaseException)))
    return out
case('exit_forms', exit_forms)
def exit_cleanup():
    log = []
    def f():
        try:
            sys.exit(2)
        finally:
            log.append('finally')
    try:
        f()
    except SystemExit as e:
        log.append(e.code)
    try:
        try:
            exit(1)
        except Exception:
            log.append('wrong')
    except BaseException as e:
        log.append(type(e).__name__)
    return log
case('exit_cleanup', exit_cleanup)

def context_plain():
    try:
        raise KeyError('a')
    except KeyError as e:
        return ctx_name(e)
case('context_plain', context_plain)
def context_nested():
    try:
        try:
            raise KeyError('a')
        except KeyError:
            raise ValueError('b')
    except ValueError as e:
        return ctx_name(e), ctx_name(e.__context__)
case('context_nested', context_nested)
def context_after_handler():
    try:
        raise KeyError('a')
    except KeyError:
        pass
    try:
        raise ValueError('b')
    except ValueError as e:
        return ctx_name(e)
case('context_after_handler', context_after_handler)
def context_return_in_handler():
    def f(i):
        try:
            raise KeyError(i)
        except KeyError:
            return i
    for i in range(50): f(i)
    def g():
        for i in range(20):
            try:
                raise KeyError(i)
            except KeyError:
                if i % 2: continue
                if i == 18: break
    g()
    try:
        raise ValueError('b')
    except ValueError as e:
        return ctx_name(e), sys.exc_info()[0].__name__
case('context_return_in_handler', context_return_in_handler)
def context_called_from_handler():
    def inner():
        try:
            raise ValueError('inner')
        except ValueError as e:
            return ctx_name(e)
    try:
        raise KeyError('outer')
    except KeyError:
        return inner()
case('context_called_from_handler', context_called_from_handler)
def context_generator():
    def gen():
        try:
            raise KeyError('g')
        except KeyError:
            yield 1
            yield 2
    it = gen(); next(it)
    try:
        raise ValueError('outside')
    except ValueError as e:
        first = ctx_name(e)
    next(it)
    it2 = gen(); next(it2); del it2
    it.close()
    try:
        raise ValueError('later')
    except ValueError as e:
        second = ctx_name(e)
    return first, second
case('context_generator', context_generator)
def context_deep():
    def rec(n):
        if n == 0:
            try:
                raise KeyError('deep')
            except KeyError as e:
                return ctx_name(e)
        return rec(n - 1)
    def rec_handling(n):
        if n == 0:
            try:
                raise ValueError('deep')
            except ValueError as e:
                return ctx_name(e)
        try:
            raise KeyError(n)
        except KeyError:
            return rec_handling(n - 1)
    return rec(300), rec_handling(100)
case('context_deep', context_deep)
def bare_raise():
    out = []
    try:
        raise
    except RuntimeError as e:
        out.append(str(e))
    try:
        try:
            raise KeyError('k')
        except KeyError:
            pass
        raise
    except RuntimeError as e:
        out.append(str(e))
    def reraise():
        raise
    try:
        try:
            raise KeyError('k')
        except KeyError:
            reraise()
    except KeyError as e:
        out.append(repr(e))
    out.append(sys.exc_info())
    return out
case('bare_raise', bare_raise)
def with_context():
    class C:
        def __enter__(self): return self
        def __exit__(self, *a): return True
    with C():
        raise KeyError('k')
    try:
        raise ValueError('after with')
    except ValueError as e:
        return ctx_name(e)
case('with_context', with_context)
def finally_context():
    def f():
        try:
            raise KeyError('k')
        finally:
            pass
    try:
        f()
    except KeyError:
        pass
    try:
        raise ValueError('v')
    except ValueError as e:
        return ctx_name(e)
case('finally_context', finally_context)
def async_context():
    async def agen():
        yield 1
    async def main():
        out = []
        async for v in agen():
            out.append(v)
        try:
            raise ValueError('v')
        except ValueError as e:
            out.append(ctx_name(e))
        return out
    c = main()
    try:
        c.send(None)
    except StopIteration as s:
        return s.value
case('async_context', async_context)
def stop_iteration_deep():
    def chain(n):
        if n == 0:
            yield 1
            return 'done'
        r = yield from chain(n - 1)
        return r
    def run():
        g = chain(200)
        out = [v for v in g]
        try:
            raise ValueError('v')
        except ValueError as e:
            out.append(ctx_name(e))
        return out
    return run()
case('stop_iteration_deep', stop_iteration_deep)
