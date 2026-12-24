# Exception classes: instance attributes, subclasses of the builtin
# exceptions, CPython's hierarchy, several arguments, and chaining with
# `raise ... from`. Runs unchanged on CPython.

# ---- instance attributes on classes written in Python
class HttpError(Exception):
    def __init__(self, status, message):
        super().__init__(message)
        self.status = status

e = HttpError(404, 'not found')
assert (e.status, str(e), e.args) == (404, 'not found', ('not found',))
try:
    raise HttpError(500, 'boom')
except HttpError as caught:
    assert caught.status == 500 and str(caught) == 'boom'

class Plain(Exception):
    pass

p = Plain('x')
p.code = 3
p.extra = [1, 2]
assert (p.code, p.extra, p.args) == (3, [1, 2], ('x',))
assert hasattr(p, 'code') and not hasattr(p, 'other')
del p.code
assert not hasattr(p, 'code')

# the arguments are kept even when __init__ does not pass them on
class NoSuper(Exception):
    def __init__(self, msg, code):
        self.code = code

n = NoSuper('x', 2)
assert (n.code, n.args, str(n)) == (2, ('x', 2), "('x', 2)")

class Repacked(Exception):
    def __init__(self, a, b):
        super().__init__(a + b)

assert (Repacked(1, 2).args, str(Repacked(1, 2))) == ((3,), '3')

class Emptied(Exception):
    def __init__(self, a, b):
        super().__init__()

assert (Emptied(1, 2).args, str(Emptied(1, 2))) == ((), '')

class Keyword(Exception):
    def __init__(self, msg, *, code=0, **extra):
        super().__init__(msg)
        self.code = code
        for name, value in extra.items():
            setattr(self, name, value)

k = Keyword('m', code=5, user='ana', retry=True)
assert (str(k), k.code, k.user, k.retry) == ('m', 5, 'ana', True)

class Described(Exception):
    level = 'high'

    @property
    def code(self):
        return self.args[1]

    def describe(self):
        return '%s:%s:%d' % (self.level, self.args[0], self.code)

assert Described('m', 7).describe() == 'high:m:7'

class Custom(Exception):
    def __str__(self):
        return 'custom ' + str(self.args[0])

assert str(Custom('z')) == 'custom z'

# attributes survive re-raising and finally blocks
log = []
def fails():
    err = Plain('m')
    err.tag = 7
    try:
        raise err
    finally:
        log.append('finally')
try:
    try:
        fails()
    except Plain:
        raise
except Plain as again:
    log.append(again.tag)
assert log == ['finally', 7]


# ---- subclasses of the builtin exceptions
class BadValue(ValueError):
    pass

class MissingKey(KeyError):
    pass

class Broken(RuntimeError):
    def __init__(self, part, why):
        super().__init__('%s is broken: %s' % (part, why))
        self.part = part

try:
    raise BadValue('bad')
except ValueError as v:
    assert type(v).__name__ == 'BadValue' and str(v) == 'bad' and isinstance(v, Exception)
try:
    raise MissingKey('k')
except KeyError as m:
    assert str(m) == "'k'" and m.args == ('k',)
try:
    raise Broken('pump', 'no power')
except Exception as b:
    assert (b.part, str(b)) == ('pump', 'pump is broken: no power')
try:
    raise BadValue()
except (KeyError, ValueError):
    pass
assert repr(BadValue()) == 'BadValue()' and repr(BadValue('a')) == "BadValue('a')"
assert repr(BadValue('a', 2)) == "BadValue('a', 2)"

for base in (TypeError, IndexError, AttributeError, OSError, ZeroDivisionError, NotImplementedError,
             AssertionError, NameError, ImportError, StopIteration, LookupError, ArithmeticError):
    scope = {'base': base}
    exec('class Sub(base):\n    pass\n', scope)
    sub = scope['Sub']('m')
    sub.note = base.__name__
    assert isinstance(sub, base) and sub.note == base.__name__ and sub.args == ('m',)

# several exception bases, and a mixin after the exception
class AppError(Exception):
    pass
class Level2(AppError):
    pass
class Both(Level2, ValueError):
    pass

try:
    raise Both('c')
except AppError as both:
    assert isinstance(both, ValueError)
    assert [c.__name__ for c in type(both).__mro__] == [
        'Both', 'Level2', 'AppError', 'ValueError', 'Exception', 'BaseException', 'object']

class Mixin:
    def describe(self):
        return 'mixin:' + str(self)
class Mixed(ValueError, Mixin):
    pass
assert Mixed('q').describe() == 'mixin:q'

class Quit(SystemExit):
    pass
try:
    raise Quit(3)
except SystemExit as q:
    assert q.args == (3,)

class OnlyBase(BaseException):
    pass
try:
    raise OnlyBase('q')
except Exception:
    raise AssertionError('not an Exception')
except BaseException as ob:
    assert str(ob) == 'q'


# ---- the hierarchy
assert issubclass(IndexError, LookupError) and issubclass(KeyError, LookupError)
assert issubclass(ZeroDivisionError, ArithmeticError) and issubclass(OverflowError, ArithmeticError)
assert issubclass(RecursionError, RuntimeError) and issubclass(NotImplementedError, RuntimeError)
assert issubclass(PermissionError, OSError) and issubclass(TimeoutError, OSError)
assert issubclass(FileNotFoundError, OSError) and IOError is OSError
assert issubclass(UnboundLocalError, NameError) and issubclass(ModuleNotFoundError, ImportError)
assert issubclass(UnicodeDecodeError, ValueError) and issubclass(IndentationError, SyntaxError)
assert issubclass(DeprecationWarning, Warning) and issubclass(Warning, Exception)
assert [c.__name__ for c in KeyError.__mro__] == ['KeyError', 'LookupError', 'Exception', 'BaseException', 'object']
assert not issubclass(SystemExit, Exception) and not issubclass(KeyboardInterrupt, Exception)

def caught_as(kind, action):
    try:
        action()
    except kind as err:
        return type(err).__name__
    return None

def recurse():
    return recurse()
def todo():
    raise NotImplementedError('todo')
def unbound():
    print(value)
    value = 1

assert caught_as(LookupError, lambda: [][1]) == 'IndexError'
assert caught_as(LookupError, lambda: {}['k']) == 'KeyError'
assert caught_as(ArithmeticError, lambda: 1 // 0) == 'ZeroDivisionError'
assert caught_as(RuntimeError, recurse) == 'RecursionError'
assert caught_as(RuntimeError, todo) == 'NotImplementedError'
assert caught_as(NameError, unbound) in ('UnboundLocalError', 'NameError')
def missing_module():
    import no_such_module_at_all
assert caught_as(ImportError, missing_module) == 'ModuleNotFoundError'


# ---- arguments
assert (ValueError().args, str(ValueError()), repr(ValueError())) == ((), '', 'ValueError()')
assert (ValueError('a').args, str(ValueError('a')), repr(ValueError('a'))) == (('a',), 'a', "ValueError('a')")
many = ValueError('a', 1)
assert (many.args, str(many), repr(many)) == (('a', 1), "('a', 1)", "ValueError('a', 1)")
nested = ValueError(('a', 1))
assert (nested.args, str(nested)) == ((('a', 1),), "('a', 1)")
assert (str(KeyError('k')), repr(KeyError('k')), str(KeyError()), str(KeyError('a', 'b'))) == (
    "'k'", "KeyError('k')", '', "('a', 'b')")
many.args = (1, 2, 3)
assert (many.args, str(many)) == ((1, 2, 3), '(1, 2, 3)')
many.args = ['only']
assert (many.args, str(many)) == (('only',), 'only')
many.args = ()
assert (many.args, str(many)) == ((), '')
assert (StopIteration(1, 2).value, StopIteration().value, StopIteration(5).args) == (1, None, (5,))
try:
    ValueError('x', key=1)
    raise AssertionError('expected TypeError')
except TypeError:
    pass
quoted = Plain("can't")
assert (str(quoted), repr(quoted)) == ("can't", 'Plain("can\'t")')


# ---- chaining
try:
    try:
        1 // 0
    except ZeroDivisionError as zero:
        raise ValueError('v') from zero
except ValueError as chained:
    assert type(chained.__cause__).__name__ == 'ZeroDivisionError'
    assert chained.__context__ is chained.__cause__ and chained.__suppress_context__

try:
    try:
        1 // 0
    except ZeroDivisionError:
        raise ValueError('v')
except ValueError as implicit:
    assert implicit.__cause__ is None and not implicit.__suppress_context__
    assert type(implicit.__context__).__name__ == 'ZeroDivisionError'

try:
    try:
        1 // 0
    except ZeroDivisionError:
        raise ValueError('v') from None
except ValueError as hidden:
    assert hidden.__cause__ is None and hidden.__suppress_context__
    assert type(hidden.__context__).__name__ == 'ZeroDivisionError'

try:
    raise ValueError from KeyError
except ValueError as classes:
    assert type(classes.__cause__).__name__ == 'KeyError' and classes.args == ()

def make(key, pair):
    return KeyError(key)
try:
    raise ValueError((1, 2), [3]) from make('k', (4, 5))
except ValueError as parens:
    assert parens.args == ((1, 2), [3]) and parens.__cause__.args == ('k',)

for bad in ('raise ValueError("v") from 5', 'raise 5', 'raise ValueError from "text"'):
    try:
        exec(bad, {})
        raise AssertionError('expected TypeError')
    except TypeError:
        pass

fresh = ValueError('x')
assert (fresh.__cause__, fresh.__context__, fresh.__suppress_context__) == (None, None, False)
cause = KeyError('k')
fresh.__cause__ = cause
assert fresh.__cause__ is cause and fresh.__suppress_context__
assert fresh.with_traceback(None) is fresh


# ---- compiled loops
class Counted(Exception):
    def __init__(self, n):
        super().__init__('n=%d' % n)
        self.n = n

def maybe(i):
    if i % 3 == 0:
        raise Counted(i)
    if i % 3 == 1:
        raise MissingKey(i)
    return i

def hot():
    total = 0
    for i in range(3000):
        try:
            total += maybe(i)
        except Counted as c:
            total -= c.n
        except LookupError as l:
            total += l.args[0] * 2
    return total

assert hot() == sum(-i if i % 3 == 0 else (2 * i if i % 3 == 1 else i) for i in range(3000))

def gen():
    try:
        yield 1
    except Counted as c:
        yield ('caught', c.n)
it = gen()
next(it)
assert it.throw(Counted(9)) == ('caught', 9)

print('ok')
