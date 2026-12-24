"""Chained conditional expressions, adjacent string literals, `_` as a name,
the name of an except clause, pow()."""

x = 5
assert ('a' if x > 9 else 'b' if x > 3 else 'c') == 'b'
assert [('neg' if v < 0 else 'zero' if v == 0 else 'pos') for v in (-1, 0, 1)] == ['neg', 'zero', 'pos']
pick = lambda v: 1 if v else 2 if v is None else 3
assert (pick(True), pick(None), pick(0)) == (1, 2, 3)
assert (1 if False else lambda: 2)() == 2
assert ((1 if True else 2) if False else 3) == 3

assert 'ab' 'cd' "ef" == 'abcdef'
assert ('long '
        'string') == 'long string'
assert 'x' 'y' * 2 == 'xyxy'
assert len('a' 'b' 'c') == 3


# `_` is an ordinary name
def underscore_local():
    _ = 5
    return _


assert underscore_local() == 5
assert [_ + 1 for _ in range(3)] == [1, 2, 3]
_ = 7
assert _ == 7
for _ in range(2):
    pass
assert _ == 1
a, _ = 1, 2
assert (a, _) == (1, 2)
assert sum(_ for _ in range(4)) == 6


def underscore_unused(n):
    total = 0
    for _ in range(n):
        total += 2
    first, _ = (total, 'ignored')
    return first


assert underscore_unused(5) == 10


def underscore_captured():
    _ = 'text'
    return (lambda: _)()


assert underscore_captured() == 'text'


# the name bound by `except ... as` is gone after its handler
def after_handler():
    try:
        raise KeyError('k')
    except KeyError as err:
        message = repr(err)
    try:
        return err
    except NameError as missing:
        return message, type(missing).__name__


assert after_handler() == ("KeyError('k')", 'UnboundLocalError')


def handler_closure():
    try:
        raise ValueError('boom')
    except ValueError as err:
        get = lambda: err
        inside = repr(get())
    try:
        get()
    except NameError:
        return inside, 'unbound'


assert handler_closure() == ("ValueError('boom')", 'unbound')

assert pow(2, 10) == 1024
assert pow(2, -1) == 0.5
assert pow(2.0, 3) == 8.0
assert pow(3, 200, 1000007) == 3 ** 200 % 1000007
assert pow(-7, 3, 5) == 2
assert pow(2, 0, 1) == 0
assert pow(10 ** 20, 3, 10 ** 9 + 7) == (10 ** 20) ** 3 % (10 ** 9 + 7)
try:
    pow(2, 3, 0)
    assert False
except ValueError:
    pass
