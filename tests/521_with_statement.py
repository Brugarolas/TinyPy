"""The with statement: __exit__ gets the exception and may suppress it, several managers, any target, exits by return/break/continue."""

EXPECTED = {
    'with_normal': "['enter a', 'body A', 'exit a None None NoneType']",
    'with_raising': '[\'enter a\', "exit a KeyError \'k\' traceback", "caught KeyError(\'k\')"]',
    'with_swallow': '[\'enter a\', "exit a KeyError \'k\' traceback", \'after\']',
    'with_truthy': "['suppressed', 'raised', 'raised', 'suppressed', 'raised', 'suppressed', 'raised', 'suppressed', 'raised']",
    'with_multi': "['enter a', 'enter b', 'enter c', 'body A B', 'exit c None None NoneType', 'exit b None None NoneType', 'exit a None None NoneType']",
    'with_multi_paren': "['enter a', 'enter b', 'body A B', 'exit b None None NoneType', 'exit a None None NoneType', 'enter c', 'enter d', 'body2', 'exit d None None NoneType', 'exit c None None NoneType', 'enter e', 'body3', 'exit e None None NoneType', 'enter f', 'body4 F', 'exit f None None NoneType']",
    'with_multi_raise': '[\'enter a\', \'enter b\', \'enter c\', "exit c KeyError \'k\' traceback", "exit b KeyError \'k\' traceback", \'exit a None None NoneType\', \'after\']',
    'with_enter_fails': "['enter a', 'enter b', 'exit a RuntimeError enter b traceback', 'caught enter b']",
    'with_exit_fails': '[\'enter a\', \'enter b\', \'body\', \'exit b None None NoneType\', \'exit a RuntimeError exit b traceback\', \'caught exit b\', \'enter c\', "exit c KeyError \'k\' traceback", \'caught exit c ctx KeyError\']',
    'with_returns': "('value', 'loop', 'nested', ['enter a', 'exit a None None NoneType', 'enter l0', 'exit l0 None None NoneType', 'enter l1', 'exit l1 None None NoneType', 'enter o', 'enter i', 'exit i None None NoneType', 'exit o None None NoneType'])",
    'with_targets': "(1, 2, 'B', {'k': 'C'}, [5], 6)",
    'with_no_protocol': "['TypeError', 'TypeError', 'TypeError', 'TypeError']",
    'with_files': "(True, 'xx', True, True)",
    'with_generator': "([1, 2], ['enter g', 'exit g None None NoneType', 'enter g', 'exit g GeneratorExit  traceback'])",
    'with_tb_arg': '[(True, True, True, True), (None, None, None)]',
    'with_finally_mix': '(\'r\', [\'enter a\', "exit a KeyError \'k\' traceback", \'except\', \'finally\'])',
    'with_exc_state': "('no active exception', <class 'RuntimeError'>)",
    'with_module': "('M', ['enter m', 'exit m None None NoneType'])",
    'with_module_loop': "['enter ml0', 'exit ml0 ValueError  traceback', 'enter ml1', 'exit ml1 ValueError  traceback']",
    'with_exec': "['enter e', 'exit e ValueError  traceback', 'E']",
    'with_hot': '(450015000, 0, 30000)',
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

log = []
class CM:
    def __init__(self, name, swallow=False, enter_raises=False, exit_raises=False, value=None):
        self.name = name; self.swallow = swallow; self.enter_raises = enter_raises
        self.exit_raises = exit_raises; self.value = value
    def __enter__(self):
        log.append('enter ' + self.name)
        if self.enter_raises: raise RuntimeError('enter ' + self.name)
        return self.value if self.value is not None else self.name.upper()
    def __exit__(self, exc_type, exc, tb):
        log.append('exit %s %s %s %s' % (self.name, exc_type.__name__ if exc_type else None, exc, type(tb).__name__))
        if self.exit_raises: raise RuntimeError('exit ' + self.name)
        return self.swallow
def take():
    out = list(log); log.clear(); return out

def normal():
    with CM('a') as a:
        log.append('body ' + a)
    return take()
case('with_normal', normal)
def raising():
    try:
        with CM('a'):
            raise KeyError('k')
    except KeyError as e:
        log.append('caught %r' % (e,))
    return take()
case('with_raising', raising)
def swallow():
    with CM('a', swallow=True):
        raise KeyError('k')
    log.append('after')
    return take()
case('with_swallow', swallow)
def truthy():
    out = []
    for r in (True, False, None, 1, 0, 'x', '', [0], []):
        class R:
            def __enter__(self): return self
            def __exit__(self, *a): return r
        try:
            with R(): raise ValueError
            out.append('suppressed')
        except ValueError:
            out.append('raised')
    return out
case('with_truthy', truthy)
def multi():
    with CM('a') as a, CM('b') as b, CM('c'):
        log.append('body %s %s' % (a, b))
    return take()
case('with_multi', multi)
def multi_paren():
    with (CM('a') as a, CM('b') as b):
        log.append('body %s %s' % (a, b))
    with (CM('c'), CM('d'),):
        log.append('body2')
    with (CM('e')):
        log.append('body3')
    with (CM('f')) as f:
        log.append('body4 ' + f)
    return take()
case('with_multi_paren', multi_paren)
def multi_raise():
    try:
        with CM('a'), CM('b', swallow=True), CM('c'):
            raise KeyError('k')
    except KeyError:
        log.append('caught')
    log.append('after')
    return take()
case('with_multi_raise', multi_raise)
def enter_fails():
    try:
        with CM('a'), CM('b', enter_raises=True), CM('c'):
            log.append('body')
    except RuntimeError as e:
        log.append('caught %s' % e)
    return take()
case('with_enter_fails', enter_fails)
def exit_fails():
    try:
        with CM('a'), CM('b', exit_raises=True):
            log.append('body')
    except RuntimeError as e:
        log.append('caught %s' % e)
    try:
        with CM('c', exit_raises=True):
            raise KeyError('k')
    except RuntimeError as e:
        log.append('caught %s ctx %s' % (e, type(e.__context__).__name__))
    return take()
case('with_exit_fails', exit_fails)
def returns():
    def f():
        with CM('a'):
            return 'value'
    def g():
        for i in range(3):
            with CM('l%d' % i):
                if i == 0: continue
                if i == 1: break
        return 'loop'
    def h():
        with CM('o'):
            with CM('i'):
                return 'nested'
    return f(), g(), h(), take()
case('with_returns', returns)
def targets():
    class Box: pass
    b = Box(); d = {}; l = [0]
    with CM('a', value=(1, 2)) as (x, y): pass
    with CM('b') as b.attr: pass
    with CM('c') as d['k']: pass
    with CM('d', value=[5, 6]) as [l[0], z]: pass
    take()
    return x, y, b.attr, d, l, z
case('with_targets', targets)
def no_protocol():
    out = []
    for obj in (5, object(), 'str'):
        try:
            with obj: pass
        except TypeError as e:
            out.append(type(e).__name__)
    class OnlyEnter:
        def __enter__(self): return 1
    try:
        with OnlyEnter(): pass
    except (TypeError, AttributeError) as e:
        out.append(type(e).__name__)
    return out
case('with_no_protocol', no_protocol)
def files():
    f = open('tmp_with.txt', 'w')
    try:
        with f:
            f.write('x')
            raise ValueError
    except ValueError:
        pass
    closed = f.closed
    with open('tmp_with.txt') as g, open('tmp_with.txt') as h:
        data = g.read() + h.read()
    import os; os.remove('tmp_with.txt')
    return closed, data, g.closed, h.closed
case('with_files', files)
def generator():
    def gen():
        with CM('g'):
            yield 1
            yield 2
    out = [v for v in gen()]
    it = gen(); next(it); it.close()
    return out, take()
case('with_generator', generator)
def tb_arg():
    seen = []
    class T:
        def __enter__(self): return self
        def __exit__(self, t, v, tb):
            seen.append((t is KeyError, isinstance(v, KeyError), tb is not None, v.__traceback__ is not None))
            return True
    with T(): raise KeyError
    class N:
        def __enter__(self): return self
        def __exit__(self, t, v, tb): seen.append((t, v, tb))
    with N(): pass
    return seen
case('with_tb_arg', tb_arg)
def finally_mix():
    def f():
        try:
            with CM('a'):
                raise KeyError('k')
        except KeyError:
            log.append('except')
            return 'r'
        finally:
            log.append('finally')
    return f(), take()
case('with_finally_mix', finally_mix)
def exc_state():
    with CM('a', swallow=True):
        raise KeyError('k')
    take()
    try:
        raise
    except RuntimeError as e:
        return 'no active exception', sys.exc_info()[0]
case('with_exc_state', exc_state)
with CM('m') as mod_level:
    pass
case('with_module', lambda: (mod_level, take()))
for q in range(2):
    with CM('ml%d' % q, swallow=True):
        raise ValueError
case('with_module_loop', take)
case('with_exec', lambda: (exec("with CM('e', swallow=True) as ev:\n    raise ValueError\nlog.append(ev)"), take())[1])
def hot():
    class H:
        def __init__(self): self.depth = 0; self.exits = 0
        def __enter__(self): self.depth += 1; return self
        def __exit__(self, t, v, tb): self.depth -= 1; self.exits += 1; return t is ValueError
    h = H(); acc = 0
    for i in range(30000):
        with h as hh:
            acc += hh.depth + i
            if i % 1000 == 0: raise ValueError
    return acc, h.depth, h.exits
case('with_hot', hot)
