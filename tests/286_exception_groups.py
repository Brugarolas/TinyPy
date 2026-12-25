"""ExceptionGroup and except*."""

EXPECTED = {
    'group_split': "[('V', 2, [1, 3]), ('T', 1)]",
    'naked': "('ExceptionGroup', 'KeyError', '')",
    'rest_reraised': "('g (1 sub-exception)', ['OSError'])",
    'naked_unmatched': "('TypeError passes through', ('t',))",
    'no_exception': "['else', 'finally']",
    'split_api': '(\'top (2 sub-exceptions)\', "ExceptionGroup(\'top\', [ValueError(1), ExceptionGroup(\'in\', [ValueError(3)])])", "ExceptionGroup(\'top\', [ExceptionGroup(\'in\', [TypeError(2)])])", \'in\', True, \'top\')',
    'tuple_types': "['KeyError', 'ValueError']",
    'module_level': '1',
    'module_names': '[]',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

def e1():
    out = []
    try:
        raise ExceptionGroup('g', [ValueError(1), TypeError(2), ValueError(3)])
    except* ValueError as eg:
        out.append(('V', len(eg.exceptions), [e.args[0] for e in eg.exceptions]))
    except* TypeError as eg:
        out.append(('T', len(eg.exceptions)))
    return out
case('group_split', e1)
def e2():
    r = None
    try:
        raise KeyError('k')
    except* KeyError as eg:
        r = type(eg).__name__, type(eg.exceptions[0]).__name__, eg.message
    return r
case('naked', e2)
def e3():
    try:
        try:
            raise ExceptionGroup('g', [ValueError(1), OSError(2)])
        except* ValueError:
            pass
    except ExceptionGroup as rest:
        return str(rest), [type(e).__name__ for e in rest.exceptions]
case('rest_reraised', e3)
def e4():
    try:
        try:
            raise TypeError('t')
        except* ValueError:
            pass
    except TypeError as e:
        return 'TypeError passes through', e.args
case('naked_unmatched', e4)
def e5():
    seen = []
    try:
        x = 1
    except* ValueError:
        seen.append('no')
    else:
        seen.append('else')
    finally:
        seen.append('finally')
    return seen
case('no_exception', e5)
def e6():
    g = ExceptionGroup('top', [ValueError(1), ExceptionGroup('in', [TypeError(2), ValueError(3)])])
    m, r = g.split(ValueError)
    return str(g), repr(m), repr(r), g.subgroup(TypeError).exceptions[0].message, isinstance(g, Exception), g.args[0]
case('split_api', e6)
def e7():
    out = []
    for exc in (ExceptionGroup('a', [KeyError(1)]), ValueError('v')):
        try:
            raise exc
        except* (KeyError, ValueError) as eg:
            out.append(type(eg.exceptions[0]).__name__)
    return out
case('tuple_types', e7)
try:
    raise ExceptionGroup('m', [ValueError(1)])
except* ValueError as eg:
    check('module_level', len(eg.exceptions))
check('module_names', sorted(k for k in globals() if k.startswith('.')))
