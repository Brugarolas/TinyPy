"""Text files: newline translation (open(newline=)), character counts, update streams; bytes repr."""

EXPECTED = {
    'nl_default_write': '(4, True)',
    'nl_lf_write': "(4, b'a\\nb\\n')",
    'nl_raw_write': "(5, b'a\\nb\\r\\n')",
    'nl_crlf_write': "(4, b'a\\r\\nb\\r\\n')",
    'nl_cr_write': "(4, b'a\\rb\\r')",
    'nl_writelines': "b'x\\r\\ny\\r\\n'",
    'nl_universal_read': "('a\\nb\\nc\\nd', ['a\\n', 'b\\n', 'c\\n', 'd'], True, 'a\\n', 'b\\nc\\nd')",
    'nl_raw_read': "('a\\r\\nb\\rc\\nd', ['a\\r\\n', 'b\\r', 'c\\n', 'd'], True, 'a\\r\\n', 'b\\rc\\nd')",
    'nl_lf_read': "('a\\r\\nb\\rc\\nd', ['a\\r\\n', 'b\\rc\\n', 'd'], True, 'a\\r\\n', 'b\\rc\\nd')",
    'nl_cr_read': "('a\\r\\nb\\rc\\nd', ['a\\r', '\\nb\\r', 'c\\nd'], True, 'a\\r', '\\nb\\rc\\nd')",
    'nl_crlf_read': "('a\\r\\nb\\rc\\nd', ['a\\r\\n', 'b\\rc\\nd'], True, 'a\\r\\n', 'b\\rc\\nd')",
    'nl_binary_read': "(b'a\\r\\nb\\rc\\nd', [b'a\\r\\n', b'b\\rc\\n', b'd'], True, b'a\\r\\n', b'b\\rc\\nd')",
    'nl_ends_cr': "('x\\n', ['x\\n'], True, 'x\\n', '')",
    'nl_only_crlf': "('\\n\\n', ['\\n', '\\n'], True, '\\n', '\\n')",
    'nl_empty': "('', [], True, '', '')",
    'nl_sized_read': "['', 'añ', '€😀\\n', 'b', '\\nc', '', ['a', 'ñ', '€', '😀', '\\n', 'b', '\\n', 'c', '', ''], 'añ€😀\\r\\n', b'a\\xc3\\xb1']",
    'nl_write_count': "(5, b'a\\xc3\\xb1\\xe2\\x82\\xac\\xf0\\x9f\\x98\\x80\\n')",
    'nl_bad_value': 'EXC ValueError illegal newline value: x',
    'nl_bad_type': "EXC TypeError open() argument 'newline' must be str or None, not int",
    'nl_binary_newline': "EXC ValueError binary mode doesn't take a newline argument",
    'nl_update': "(b'012', b'45', b'012X45YZ89', 'one\\n', 'two\\n')",
    'bytes_repr': '(b"\\x00\\t\\n\\r\'\\\\\\x7f\\x80\\xffA", b"it\'s", b\'say "hi"\', b\'\\\'"\', b\'\\x08\\x1b\', "b\'\'", "b\'\\\\xc3\\\\xb1\'")',
    'nl_tell': "('ab\\r\\n', 4, 'ab\\r', 'cd\\r\\nef')",
    'nl_append': "b'a\\nb\\nc'",
    'nl_big': '(True, True, 5000, 53890)',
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

N = 'tmp_newlines.txt'
def put(data):
    with open(N, 'wb') as f:
        f.write(data)
def raw():
    with open(N, 'rb') as f:
        return f.read()
def text_write(text, **kw):
    with open(N, 'w', **kw) as f:
        n = f.write(text)
    return n, raw()

case('nl_default_write', lambda: (lambda r: (r[0], r[1] == ('a' + os.linesep + 'b' + os.linesep).encode()))(text_write('a\nb\n')))
case('nl_lf_write', lambda: text_write('a\nb\n', newline='\n'))
case('nl_raw_write', lambda: text_write('a\nb\r\n', newline=''))
case('nl_crlf_write', lambda: text_write('a\nb\n', newline='\r\n'))
case('nl_cr_write', lambda: text_write('a\nb\n', newline='\r'))
case('nl_writelines', lambda: (lambda f: (f.writelines(['x\n', 'y\n']), f.close(), raw()))(open(N, 'w', newline='\r\n'))[2])
def reads(data, **kw):
    put(data)
    with open(N, **kw) as f:
        whole = f.read()
    with open(N, **kw) as f:
        lines = f.readlines()
    with open(N, **kw) as f:
        iterated = [line for line in f]
    with open(N, **kw) as f:
        first = f.readline(); rest = f.read()
    return whole, lines, iterated == lines, first, rest
MIXED = b'a\r\nb\rc\nd'
case('nl_universal_read', lambda: reads(MIXED))
case('nl_raw_read', lambda: reads(MIXED, newline=''))
case('nl_lf_read', lambda: reads(MIXED, newline='\n'))
case('nl_cr_read', lambda: reads(MIXED, newline='\r'))
case('nl_crlf_read', lambda: reads(MIXED, newline='\r\n'))
case('nl_binary_read', lambda: reads(MIXED, mode='rb'))
case('nl_ends_cr', lambda: reads(b'x\r'))
case('nl_only_crlf', lambda: reads(b'\r\n\r\n'))
case('nl_empty', lambda: reads(b''))
def sized():
    put('añ€😀\r\nb\rc'.encode())
    out = []
    with open(N) as f:
        out.append(f.read(0)); out.append(f.read(2)); out.append(f.read(3)); out.append(f.read(1)); out.append(f.read(100)); out.append(f.read(5))
    with open(N) as f:
        out.append([f.read(1) for _ in range(10)])
    with open(N, newline='') as f:
        out.append(f.read(6))
    with open(N, 'rb') as f:
        out.append(f.read(3))
    return out
case('nl_sized_read', sized)
case('nl_write_count', lambda: text_write('añ€😀\n', newline='\n'))
case('nl_bad_value', lambda: open(N, 'w', newline='x'))
case('nl_bad_type', lambda: open(N, 'w', newline=1))
case('nl_binary_newline', lambda: open(N, 'wb', newline='\n'))
def update():
    put(b'0123456789')
    with open(N, 'r+b') as f:
        a = f.read(3); f.write(b'X'); b = f.read(2); f.write(b'YZ')
        f.seek(0); c = f.read()
    with open(N, 'w+', newline='\n') as f:
        f.write('one\ntwo\n'); f.seek(0); d = f.readline(); e = f.read()
    return a, b, c, d, e
case('nl_update', update)
case('bytes_repr', lambda: (bytes([0, 9, 10, 13, 39, 92, 127, 128, 255, 65]), b"it's", b'say "hi"', b'\'"', bytes([8, 27]), repr(b''), str(b'\xc3\xb1')))
def tell():
    put(b'ab\r\ncd\r\nef')
    with open(N, newline='') as f:
        a = f.readline(); p = f.tell(); f.seek(0); b = f.read(3); f.seek(p); c = f.read()
    return a, p, b, c
case('nl_tell', tell)
def append():
    text_write('a\n', newline='\n')
    with open(N, 'a', newline='\n') as f: f.write('b\n')
    with open(N, 'a') as f: f.write('c')
    return raw()
case('nl_append', append)
def big():
    lines = ['line %d' % i for i in range(5000)]
    with open(N, 'w', newline='\r\n') as f:
        f.write('\n'.join(lines) + '\n')
    with open(N) as f:
        got = f.read()
    with open(N) as f:
        chunks = []
        while True:
            c = f.read(4096)
            if not c: break
            chunks.append(c)
    with open(N) as f:
        count = sum(1 for _ in f)
    return got == '\n'.join(lines) + '\n', ''.join(chunks) == got, count, len(raw())
case('nl_big', big)
os.remove(N)
