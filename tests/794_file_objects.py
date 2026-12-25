"""File objects (open defaults, lines, iteration) and printf-style formatting."""

EXPECTED = {
    'write': '11',
    'read_default': 'alpha\nbeta\ngamma\ndelta',
    'read_kw': 'alpha\nbeta\ngamma\ndelta',
    'read_kw2': 'alpha',
    'readline': "('alpha\\n', 'beta\\n', 'gamma\\n', 'delta', '')",
    'readlines': "['alpha\\n', 'beta\\n', 'gamma\\n', 'delta']",
    'iter': "['alpha', 'beta', 'gamma', 'delta']",
    'iter_with': "[(0, 'alpha'), (1, 'beta'), (2, 'gamma'), (3, 'delta')]",
    'attrs': "('tmp_probe5.txt', 'r', False, None, True)",
    'binary': "b'alpha'",
    'binary_lines': "[b'alpha\\n', b'beta\\n']",
    'append': 'end',
    'seek': "('beta', 10, 'alpha')",
    'closed_read': 'EXC ValueError I/O operation on closed file.',
    'missing': "EXC FileNotFoundError [Errno 2] No such file or directory: 'no_such_file_here.txt'",
    'missing_type': "EXC NameError name 'isinstance_missing' is not defined",
    'bad_mode': "EXC ValueError invalid mode: 'z'",
    'rplus': "('alp', 1)",
    'wb': '2',
    'rb_bytes': '[0, 1]',
    'file_global': 'True',
    'pct_left': '[ab      ]',
    'pct_right': '[      ab]',
    'pct_prec_s': '[ab|    x]',
    'pct_d': '   42|42   |00042|+42| 42|+0042',
    'pct_d_neg': '  -42|-42  |-0042|-42|-42|-0042',
    'pct_f': '3.14|   3.142|3.1     |-0003.14|+2.5|2|1.500000',
    'pct_e': '1.234568e+04|1.23e+04|1.200000E-04|12345.7|1e+20|0.0001|3.14|1E-10',
    'pct_x': 'ff|FF|10|0xff|0XFF|0o10|000000ff|0x000000ff',
    'pct_c': 'Hi😀',
    'pct_r': "'x' 'y' None",
    'pct_map': "q-007-'q'",
    'pct_star': '[   42|42   |3.14]',
    'pct_pct': '100% 5%',
    'pct_bool': '1 True False',
    'pct_float_d': '3 -3',
    'pct_big': '1000000000000000000000000000000|400000000000000000',
    'pct_inf': 'inf|00nan|-inf',
    'pct_err1': 'EXC TypeError format argument: %d requires a real number, not str',
    'pct_err2': 'EXC TypeError not enough arguments for format string (got 1)',
    'pct_err3': 'EXC TypeError not all arguments converted during string formatting (required 1, got 2)',
    'pct_err4': 'EXC ValueError unsupported format %z at position 0',
    'pct_err5': "EXC KeyError 'k'",
    'pct_unicode': '[   añ|ñ    |ñ]',
    'pct_single': 'a and b [1, 2]',
    'pct_dict_noconv': 'abc',
}

import os
def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

T = 'tmp_probe5.txt'
def w1():
    # newline='\n': the same bytes on every platform (the default writes os.linesep)
    with open(T, 'w', newline='\n') as f:
        n = f.write('alpha\nbeta\n')
        f.writelines(['gamma\n', 'delta'])
    return n
case('write', w1)
case('read_default', lambda: open(T).read())
case('read_kw', lambda: open(T, mode='r', encoding='utf-8').read())
case('read_kw2', lambda: open(file=T, mode='rt').read(5))
case('readline', lambda: (lambda f: (f.readline(), f.readline(), f.readline(), f.readline(), f.readline()))(open(T)))
case('readlines', lambda: open(T).readlines())
case('iter', lambda: [line.rstrip('\n') for line in open(T)])
def it2():
    out = []
    with open(T) as f:
        for i, line in enumerate(f):
            out.append((i, line.strip()))
    return out
case('iter_with', it2)
case('attrs', lambda: (lambda f: (f.name, f.mode, f.closed, f.close(), f.closed))(open(T)))
case('binary', lambda: open(T, 'rb').read(5))
case('binary_lines', lambda: open(T, 'rb').readlines()[:2])
def app():
    with open(T, 'a') as f: f.write('\nend')
    with open(T) as f: return f.read().split('\n')[-1]
case('append', app)
def seek():
    f = open(T)
    f.seek(6)
    a = f.read(4)
    p = f.tell()
    f.seek(0)
    b = f.read(5)
    f.close()
    return a, p, b
case('seek', seek)
def closed():
    f = open(T); f.close()
    return f.read()
case('closed_read', closed)
case('missing', lambda: open('no_such_file_here.txt'))
case('missing_type', lambda: isinstance_missing())
def isinstance_missing():
    try:
        open('no_such_file_here.txt')
    except FileNotFoundError as e:
        return 'FileNotFoundError', isinstance(e, OSError)
case('bad_mode', lambda: open(T, 'z'))
case('rplus', lambda: (lambda f: (f.read(3), f.write('X'), f.close()))(open(T, 'r+'))[:2])
case('wb', lambda: (lambda f: (f.write(b'\x00\x01'), f.close()))(open(T, 'wb'))[0])
case('rb_bytes', lambda: list(open(T, 'rb').read()))
os.remove(T)
case('file_global', lambda: __file__.endswith('.py'))

case('pct_left', lambda: '[%-8s]' % 'ab')
case('pct_right', lambda: '[%8s]' % 'ab')
case('pct_prec_s', lambda: '[%.2s|%5.1s]' % ('abcdef', 'xyz'))
case('pct_d', lambda: '%5d|%-5d|%05d|%+d|% d|%+05d' % (42, 42, 42, 42, 42, 42))
case('pct_d_neg', lambda: '%5d|%-5d|%05d|%+d|% d|%.4d' % (-42, -42, -42, -42, -42, -42))
case('pct_f', lambda: '%.2f|%8.3f|%-8.1f|%08.2f|%+.1f|%.0f|%f' % (3.14159, 3.14159, 3.14159, -3.14159, 2.5, 2.5, 1.5))
case('pct_e', lambda: '%e|%.2e|%E|%g|%g|%g|%.3g|%G' % (12345.678, 12345.678, 0.00012, 12345.678, 1e20, 0.0001, 3.14159, 1e-10))
case('pct_x', lambda: '%x|%X|%o|%#x|%#X|%#o|%08x|%#010x' % (255, 255, 8, 255, 255, 8, 255, 255))
case('pct_c', lambda: '%c%c%c' % (72, 'i', 0x1F600))
case('pct_r', lambda: '%r %a %s' % ('x', 'y', None))
case('pct_map', lambda: '%(a)s-%(b)03d-%(a)r' % {'a': 'q', 'b': 7})
case('pct_star', lambda: '[%*d|%-*d|%.*f]' % (5, 42, 5, 42, 2, 3.14159))
case('pct_pct', lambda: '100%% %d%%' % 5)
case('pct_bool', lambda: '%d %s %r' % (True, True, False))
case('pct_float_d', lambda: '%d %i' % (3.99, -3.99))
case('pct_big', lambda: '%d|%x' % (10**30, 2**70))
case('pct_inf', lambda: '%f|%05.1f|%e' % (float('inf'), float('nan'), float('-inf')))
case('pct_err1', lambda: '%d' % 'x')
case('pct_err2', lambda: '%d %d' % (1,))
case('pct_err3', lambda: '%d' % (1, 2))
case('pct_err4', lambda: '%z' % 1)
case('pct_err5', lambda: '%(k)s' % {'a': 1})
case('pct_unicode', lambda: '[%5s|%-5s|%.1s]' % ('añ', 'ñ', 'ñu'))
case('pct_single', lambda: '%s and %s' % ('a', 'b') + ' %s' % [1, 2])
case('pct_dict_noconv', lambda: 'abc' % {'a': 1})
