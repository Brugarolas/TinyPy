import sys
import traceback

# --- attributes on instances of the builtin exception types
e = ValueError('x')
e.code = 404
e.items = [1, 2]
assert e.code == 404 and e.items == [1, 2]
assert hasattr(e, 'code') and not hasattr(e, 'missing') and getattr(e, 'missing', 7) == 7
assert e.__dict__['code'] == 404 and 'items' in e.__dict__ and 'missing' not in e.__dict__
setattr(e, 'dynamic', 'd')
assert getattr(e, 'dynamic') == 'd'
del e.code
assert not hasattr(e, 'code')
try:
    del e.code
    assert False
except AttributeError:
    pass
try:
    e.missing
    assert False
except AttributeError as err:
    assert str(err) == "'ValueError' object has no attribute 'missing'"
assert e.args == ('x',) and str(e) == 'x' and repr(e) == "ValueError('x')"

other = ValueError('y')
assert not hasattr(other, 'items')

e = TypeError('t')
e.callback = lambda v: v * 2
assert e.callback(21) == 42

try:
    raise_me = KeyError('k')
    raise_me.where = 'table'
    raise raise_me
except LookupError as caught:
    assert caught is raise_me and caught.where == 'table' and str(caught) == "'k'"

try:
    [][3]
except IndexError as caught:
    caught.container = 'list'
    assert caught.container == 'list'

for kind in (BaseException, Exception, OSError, StopIteration, RuntimeError, AssertionError):
    instance = kind('m')
    instance.extra = kind.__name__
    assert instance.extra == kind.__name__ and instance.args == ('m',)

stop = StopIteration(3)
stop.tag = 't'
assert stop.value == 3 and stop.tag == 't'

def many():
    made = []
    for i in range(400):
        item = ValueError(i)
        item.n = i
        item.square = i * i
        made.append(item)
    return sum(item.n + item.square for item in made)
assert many() == sum(i + i * i for i in range(400))

# --- a Python class before the native base
class Mixin:
    kind = 'mixin'
    def describe(self):
        return 'described:' + str(self)
    def tag(self):
        return 'mixin-tag'

class Tagged:
    def tag(self):
        return 'tagged'

class MixedValue(Mixin, ValueError):
    pass

mixed = MixedValue('bad')
assert MixedValue.__mro__ == (MixedValue, Mixin, ValueError, Exception, BaseException, object)
assert MixedValue.__base__ is ValueError and MixedValue.__bases__ == (Mixin, ValueError)
assert mixed.describe() == 'described:bad' and mixed.kind == 'mixin' and mixed.tag() == 'mixin-tag'
assert isinstance(mixed, ValueError) and isinstance(mixed, Mixin)
mixed.field = 1
assert mixed.field == 1
try:
    raise MixedValue('boom', 2)
except ValueError as caught:
    assert type(caught) is MixedValue and caught.args == ('boom', 2)

class MixedKey(Mixin, Tagged, KeyError):
    def __init__(self, key, extra):
        super().__init__(key)
        self.extra = extra

try:
    raise MixedKey('k', 'x')
except LookupError as caught:
    assert caught.args == ('k',) and caught.extra == 'x' and caught.tag() == 'mixin-tag' and str(caught) == "'k'"
assert MixedKey.__mro__ == (MixedKey, Mixin, Tagged, KeyError, LookupError, Exception, BaseException, object)

class AppError(Exception):
    def __init__(self, message, code=0):
        super().__init__(message)
        self.code = code

class MixedApp(Mixin, AppError):
    pass

class MixedBoth(Mixin, AppError, ValueError):
    pass

app = MixedApp('msg', code=9)
assert app.code == 9 and app.args == ('msg',) and app.describe() == 'described:msg'
assert MixedApp.__base__ is AppError
both = MixedBoth('msg', 3)
assert both.code == 3 and isinstance(both, ValueError) and isinstance(both, AppError)
assert MixedBoth.__mro__ == (MixedBoth, Mixin, AppError, ValueError, Exception, BaseException, object)

class Recording:
    def __setattr__(self, name, value):
        object.__setattr__(self, name, ('set', value))

class RecordingError(Recording, Exception):
    pass

recording = RecordingError('m')
recording.z = 1
assert recording.z == ('set', 1)

class InitMixin:
    def __init__(self, *args):
        super().__init__(*args)
        self.inited = True

class InitError(InitMixin, RuntimeError):
    pass

inited = InitError('a', 'b')
assert inited.inited and inited.args == ('a', 'b')

class DictMixin:
    def total(self):
        return sum(self.values())

class Totals(DictMixin, dict):
    pass

totals = Totals()
totals['a'] = 1
totals['b'] = 2
assert totals.total() == 3 and isinstance(totals, dict) and Totals.__base__ is dict

# --- add_note
noted = ValueError('v')
assert not hasattr(noted, '__notes__')
noted.add_note('first')
noted.add_note('second')
assert noted.__notes__ == ['first', 'second']
try:
    noted.add_note(5)
    assert False
except TypeError:
    pass
mixed.add_note('on a python class')
assert mixed.__notes__ == ['on a python class']

try:
    try:
        raise KeyError('k')
    except KeyError as inner:
        inner.add_note('while loading the table')
        raise
except KeyError as outer:
    assert outer.__notes__ == ['while loading the table']
    lines = ''.join(traceback.format_exception(outer)).rstrip().split('\n')
    assert lines[-2:] == ["KeyError: 'k'", 'while loading the table']
    assert traceback.format_exc().rstrip().split('\n')[-1] == 'while loading the table'

# --- traceback objects
def level3():
    raise ValueError('deep')

def level2():
    level3()

def level1():
    level2()

def names(tb):
    out = []
    while tb is not None:
        out.append(tb.tb_frame.f_code.co_name)
        assert tb.tb_lineno > 0 and isinstance(tb.tb_frame.f_lineno, int)
        tb = tb.tb_next
    return out

assert ValueError('fresh').__traceback__ is None

def catch():
    try:
        level1()
    except ValueError as caught:
        return caught, caught.__traceback__, sys.exc_info(), sys.exception()

caught, tb, info, current = catch()
assert type(tb).__name__ == 'traceback'
assert names(tb) == ['catch', 'level1', 'level2', 'level3']
assert tb.tb_frame.f_code.co_filename.endswith('285_exception_extras.py')
assert info[0] is ValueError and info[1] is caught and names(info[2]) == names(tb)
assert current is caught
assert sys.exc_info() == (None, None, None) and sys.exception() is None

innermost = tb
while innermost.tb_next is not None:
    innermost = innermost.tb_next
source = open(innermost.tb_frame.f_code.co_filename, 'r').read().split('\n')
assert source[innermost.tb_lineno - 1].strip() == "raise ValueError('deep')"

formatted = traceback.format_tb(tb)
assert len(formatted) == 4
for entry in formatted:
    assert entry.startswith('  File "') and entry.endswith('\n')
assert 'in level3' in formatted[3] and "raise ValueError('deep')" in formatted[3]
extracted = traceback.extract_tb(tb)
assert [name for (filename, lineno, name, line) in extracted] == ['catch', 'level1', 'level2', 'level3']
assert extracted[3][3] == "raise ValueError('deep')" and extracted[3][1] == innermost.tb_lineno
assert traceback.format_tb(None) == [] and traceback.extract_tb(None) == []

text = ''.join(traceback.format_exception(type(caught), caught, tb))
assert text.startswith('Traceback (most recent call last):') and text.rstrip().endswith('ValueError: deep')

# with_traceback moves a traceback to another exception
wrapped = RuntimeError('wrapped').with_traceback(tb.tb_next)
assert names(wrapped.__traceback__) == ['level1', 'level2', 'level3']
assert wrapped.with_traceback(None) is wrapped and wrapped.__traceback__ is None
try:
    wrapped.with_traceback(5)
    assert False
except TypeError:
    pass
caught.__traceback__ = None
assert caught.__traceback__ is None

def reraise():
    try:
        level2()
    except ValueError as first:
        saved = first.__traceback__
    try:
        raise RuntimeError('again').with_traceback(saved)
    except RuntimeError as second:
        return names(second.__traceback__)
assert reraise()[-2:] == ['level2', 'level3']

def generator():
    yield 1
    raise KeyError('from generator')

try:
    for value in generator():
        pass
except KeyError as caught:
    assert names(caught.__traceback__)[-1] == 'generator'

def churn():
    kept = []
    for i in range(300):
        try:
            level1()
        except ValueError as caught:
            caught.index = i
            caught.add_note('pass %d' % i)
            kept.append((caught, caught.__traceback__))
    return kept
for i, (caught, tb) in enumerate(churn()):
    assert caught.index == i and caught.__notes__ == ['pass %d' % i]
    assert names(tb) == ['churn', 'level1', 'level2', 'level3']

print('ok')
