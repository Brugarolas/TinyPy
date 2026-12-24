"""Format specifications: f-strings, str.format, format(), __format__."""

EXPECTED = {
    'f_conv': "'ab'   3.14159   [1]  |'ab'",
    'f_nested': '[    3.14] [      42] [***ab***] [3.1] [      42]',
    'f_slice': "[20, 30] [10, 30] [1, 2] 'a'",
    'f_dict': '1 2 [1, 2, 3]',
    'f_lambda': '8    42 True',
    'f_types': '42 12_345_678 +42 ff 0XFF 0b101 00000101 1.234500e+03 25.000000% 25.6%      3.142| 42    |   42  | 000042| -   42|',
    'f_float': '2.0 1.23e+03 1e+20 3.14159 1,234,567.89 inf    nan|   1.5| -0.0 1.00e-07 1.23457e+08',
    'f_str': 'ab   |   ab| ab  |a|ab000|ab|···añb|  [1, 2]',
    'f_int_float': '7.00 7.000000e+00   7.0| 100,000,000,000,000,000,000 400000000000000000 -5 -0o5 A',
    'f_err1': "EXC ValueError Unknown format code 'd' for object of type 'str'",
    'f_err2': 'EXC ValueError Precision not allowed in integer format specifier',
    'f_err3': "EXC ValueError Unknown format code 'd' for object of type 'float'",
    'f_err4': 'EXC ValueError Sign not allowed in string format specifier',
    'fmt_basic': '1 a None',
    'fmt_index': "b a 'b'",
    'fmt_kw': "7   'x' 007",
    'fmt_mixed': '1 v 2',
    'fmt_attr': "3 y 'x' v   0",
    'fmt_nested': 'EXC IndexError Replacement index 4 out of range for positional args tuple',
    'fmt_misc': '1,234,567 1_234_567 +5 ff 0b101 1.234500e+03 25.000000%    c    a**** 0003.142',
    'fmt_brace': '{} 1 {2}',
    'fmt_mix_err': 'EXC ValueError cannot switch from automatic field numbering to manual field specification',
    'fmt_mix_err2': 'EXC ValueError cannot switch from manual field specification to automatic field numbering',
    'fmt_missing': 'EXC IndexError Replacement index 1 out of range for positional args tuple',
    'fmt_kw_missing': "EXC KeyError 'x'",
    'fmt_single_open': "EXC ValueError Single '{' encountered in format string",
    'fmt_single_close': "EXC ValueError Single '}' encountered in format string",
    'fmt_conv_bad': 'EXC ValueError Unknown conversion specifier z',
    'fmt_map': '1-  2',
    'fmt_star': '1 212',
    'fmt_builtin': "('3.14', '   42', 's', 'ff', '::5', '1.0', 'None')",
    'fmt_hook': "('P<1|abc>', 'P<2|>3>|P<3|>', 'P<4|x>|P<5|>|  pstr', '  qstr|qstr')",
    'fmt_width_unicode': '   ñu|é···| 日本  |',
    'fmt_bool_none': 'True None  False',
    'pct_still': '  2.2|3   |x',
}

def case(name, fn):
    try:
        got = str(fn())
    except Exception as e:
        got = 'EXC %s %s' % (type(e).__name__, e)
    assert got == EXPECTED[name], (name, got, EXPECTED[name])


def check(name, value):
    assert str(value) == EXPECTED[name], (name, value, EXPECTED[name])

x = 3.14159; n = 42; s = 'ab'; w = 8; p = 2; d = {'k': [1, 2, 3]}; L = [10, 20, 30]
case('f_conv', lambda: f'{s!r} {x!s:>9} {[1]!r:^7}|{s!a}')
case('f_nested', lambda: f'[{x:{w}.{p}f}] [{n:>{w}}] [{s:*^{w}}] [{x:.{p}}] [{n:{w}d}]')
case('f_slice', lambda: f'{L[1:]} {L[::2]} {d["k"][0:2]} {s[0:1]!r}')
case('f_dict', lambda: f'{ {"a": 1}["a"] } {len({1, 2})} {d["k"]}')
case('f_lambda', lambda: f'{(lambda v: v * 2)(4)} {n if n > 1 else 0:>5} {n != 3}')
case('f_types', lambda: f'{n:,} {12345678:_} {n:+d} {255:x} {255:#X} {5:#b} {5:08b} {1234.5:e} {0.25:%} {0.256:.1%} {x:10.3f}| {n:<6}| {n:^6}| {n:06}| {-n:=6}|')
case('f_float', lambda: f'{2.0:.3} {1234.5:.3} {1e20:g} {x:G} {1234567.891:,.2f} {float("inf"):f} {float("nan"):6}| {1.5:5}| {-0.0:.1f} {1e-7:.2e} {123456789.0:n}')
case('f_str', lambda: f'{s:5}|{s:>5}|{s:^5}|{s:.1}|{s:05}|{s:s}|{"añb":·>6}|{[1, 2]!s:>8}')
case('f_int_float', lambda: f'{7:.2f} {7:e} {7:5.1f}| {10**20:,} {2**70:x} {-5:x} {-5:#o} {65:c}')
case('f_err1', lambda: f'{s:d}')
case('f_err2', lambda: f'{n:.2}')
case('f_err3', lambda: f'{x:d}')
case('f_err4', lambda: f'{s:+}')
case('fmt_basic', lambda: '{} {} {}'.format(1, 'a', None))
case('fmt_index', lambda: '{1} {0} {1!r}'.format('a', 'b'))
case('fmt_kw', lambda: '{a} {b!r:>5} {a:03d}'.format(a=7, b='x'))
case('fmt_mixed', lambda: '{} {k} {}'.format(1, 2, k='v'))
case('fmt_attr', lambda: '{0.real} {a[1]} {a[0]!r} {d[k]} {0.imag:>3}'.format(3, a=['x', 'y'], d={'k': 'v'}))
case('fmt_nested', lambda: '{:{w}.{p}f}|{:>{w}}|{:{}}|{:{fill}^{w}}'.format(3.14159, 'r', 5, 4, w=8, p=2, fill='*'))
case('fmt_misc', lambda: '{:,} {:_} {:+d} {:x} {:#b} {:e} {:%} {:^7} {:*<5} {:08.3f}'.format(1234567, 1234567, 5, 255, 5, 1234.5, 0.25, 'c', 'a', 3.14159))
case('fmt_brace', lambda: '{{}} {} {{{}}}'.format(1, 2))
case('fmt_mix_err', lambda: '{} {0}'.format(1))
case('fmt_mix_err2', lambda: '{0} {}'.format(1))
case('fmt_missing', lambda: '{} {}'.format(1))
case('fmt_kw_missing', lambda: '{x}'.format(y=1))
case('fmt_single_open', lambda: '{'.format(1))
case('fmt_single_close', lambda: '}'.format(1))
case('fmt_conv_bad', lambda: '{!z}'.format(1))
case('fmt_map', lambda: '{a}-{b:>3}'.format_map({'a': 1, 'b': 2}))
case('fmt_star', lambda: '{} {}'.format(*[1, 2]) + '{x}{y}'.format(**{'x': 1, 'y': 2}))
case('fmt_builtin', lambda: (format(3.14159, '.2f'), format(42, '>5'), format('s'), format(255, 'x'), format(5, ':>3'), format(1.0), format(None)))
class P:
    def __init__(self, v): self.v = v
    def __format__(self, spec): return 'P<%s|%s>' % (self.v, spec)
    def __str__(self): return 'pstr'
class Q:
    def __str__(self): return 'qstr'
case('fmt_hook', lambda: (format(P(1), 'abc'), '{:>3}|{}'.format(P(2), P(3)), f'{P(4):x}|{P(5)}|{P(6)!s:>6}', '{!s:>6}|{}'.format(Q(), Q())))
case('fmt_width_unicode', lambda: '{:>5}|{:·<4}|{:^5}|'.format('ñu', 'é', '日本'))
case('fmt_bool_none', lambda: '{} {!r} {!s:>6}'.format(True, None, False))
case('pct_still', lambda: '%5.1f|%-4d|%s' % (2.25, 3, 'x'))
