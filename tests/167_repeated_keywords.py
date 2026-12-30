# A keyword given twice by name in a call is a SyntaxError, as in CPython.
def f(*args, **kwargs):
    return args, kwargs


def syntax_error(src):
    try:
        exec(src, {'f': f})
    except SyntaxError as e:
        return str(e).startswith('keyword argument repeated: ') and str(e).split(': ')[1].split(' ')[0]
    return None


assert syntax_error('f(key=1, key=2)') == 'key'
assert syntax_error('f(1, a=1, b=2, a=3)') == 'a'
assert syntax_error('f(a=1, **{}, a=2)') == 'a'
assert syntax_error('max((x for x in []), key=None, default=0, key=abs)') == 'key'
assert syntax_error('def g(xs):\n    return sorted((x for x in xs), reverse=True, reverse=False)') == 'reverse'
assert syntax_error('f(a=1, b=2)') is None
assert syntax_error('f(**{"a": 1}, **{"b": 2})') is None

print('ok')
