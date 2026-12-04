# try/except executed by the register VM: handlers, nesting, unwinding
# through calls, loops and the state a handler observes.

def catch(f, *args):
    try:
        f(*args)
    except Exception as e:
        return type(e).__name__
    return None


def raises_key():
    d = {}
    return d['missing']


# handler sees locals assigned before the exception
def partial_progress():
    a = 1
    try:
        a = 2
        b = 3
        raises_key()
        a = 4
    except KeyError:
        return (a, b)

assert partial_progress() == (2, 3)


# a local deleted inside the try body is unbound in the handler
def deleted_in_try():
    x = 1
    try:
        del x
        raises_key()
    except KeyError:
        try:
            return x
        except UnboundLocalError:
            return 'unbound'

assert deleted_in_try() == 'unbound'


# nested try: the inner handler re-raises, the outer one catches
def nested():
    log = []
    try:
        try:
            raises_key()
        except KeyError:
            log.append('inner')
            raise
    except KeyError:
        log.append('outer')
    return log

assert nested() == ['inner', 'outer']


# an exception raised by a handler goes to the next outer try
def raise_in_handler():
    try:
        try:
            raises_key()
        except KeyError:
            raise ValueError('from handler')
    except ValueError as e:
        return str(e)

assert raise_in_handler() == 'from handler'


# an exception while evaluating `except <expr>` is not caught by that try
def bad_except_expr():
    try:
        try:
            raises_key()
        except undefined_name:
            return 'wrong'
    except NameError:
        return 'name error'

assert bad_except_expr() == 'name error'


# tuples of classes, bare except, no match falls through
def classify(exc):
    try:
        raise exc
    except (TypeError, ValueError):
        return 'type/value'
    except KeyError:
        return 'key'
    except:
        return 'other'

assert classify(ValueError()) == 'type/value'
assert classify(TypeError) == 'type/value'
assert classify(KeyError('k')) == 'key'
assert classify(IndexError()) == 'other'


def no_match():
    try:
        raises_key()
    except ValueError:
        return 'wrong'

assert catch(no_match) == 'KeyError'


# invalid except clause
def invalid_clause():
    try:
        raises_key()
    except 42:
        pass

assert catch(invalid_clause) == 'TypeError'


# break / continue / return out of try and except bodies
def loop_control():
    out = []
    for i in range(6):
        try:
            if i == 1:
                continue
            if i == 4:
                break
            if i == 2:
                raises_key()
            out.append(i)
        except KeyError:
            out.append('k')
            continue
    return out

assert loop_control() == [0, 'k', 3]


def return_from_try():
    for i in range(3):
        try:
            return i
        except Exception:
            pass

assert return_from_try() == 0

# after returning from inside a try, later raises are not caught by the dead handler
def after_return():
    return_from_try()
    raises_key()

assert catch(after_return) == 'KeyError'


# many iterations with an exception each time: the frame's handler stack stays balanced
def stress(n):
    hits = 0
    for i in range(n):
        try:
            if i % 2:
                raise ValueError(i)
            hits += 1
        except ValueError as e:
            hits += 10
    return hits

assert stress(1000) == 500 + 5000


# exception crossing several Python frames
def level3():
    raise IndexError('deep')

def level2():
    return level3()

def level1():
    try:
        return level2()
    except IndexError as e:
        return 'caught ' + str(e)

assert level1() == 'caught deep'


# the exception object is available to the handler and after it
def as_name():
    try:
        raise ValueError('payload')
    except ValueError as e:
        captured = e
    return captured.args

assert as_name() == ('payload',)


# a try inside a class body, catching an exception raised by a callee:
# the class being defined stays current for the rest of the body
def failing():
    raise RuntimeError('in callee')

class WithTry:
    a = 1
    try:
        failing()
    except RuntimeError:
        b = 2
    c = 3
    def method(self):
        return self.a + self.b + self.c

assert WithTry().method() == 6


# try/except at module level (exec frame)
try:
    raises_key()
except KeyError:
    module_level = 'ok'
assert module_level == 'ok'


# traceback of an unhandled exception records each frame once
import traceback

def tb_inner():
    raise ValueError('tb')

def tb_outer():
    try:
        tb_inner()
    except KeyError:
        pass

try:
    tb_outer()
except ValueError:
    text = traceback.format_exc()
assert 'tb_outer' in text and 'tb_inner' in text, text
assert text.count('in tb_inner') == 1, text
assert text.count('in tb_outer') == 1, text

print('ok')
