# JavaScript-style str methods (String.prototype names and semantics).
s = 'Hello, World'
u = 'héllo wörld ñ 日本語'

assert s.includes('World') and not s.includes('world') and s.includes('o', 4) and not s.includes('H', 1)
assert s.indexOf('o') == 4 and s.indexOf('o', 5) == 8 and s.indexOf('x') == -1 and s.indexOf('', 3) == 3
assert s.lastIndexOf('o') == 8 and s.lastIndexOf('o', 7) == 4 and s.lastIndexOf('o', 8) == 8
assert s.lastIndexOf('x') == -1 and s.lastIndexOf('') == 12 and 'canal'.lastIndexOf('a', 0) == -1
assert 'canal'.lastIndexOf('a', 2) == 1 and 'canal'.lastIndexOf('a') == 3
assert u.indexOf('ö') == 7 and u.lastIndexOf('l') == 9 and u.lastIndexOf('l', 8) == 3

assert s.startsWith('Hello') and s.startsWith('World', 7) and not s.startsWith('World')
assert s.endsWith('World') and s.endsWith('Hello', 5) and not s.endsWith('Hello')
assert u.endsWith('日本語') and u.endsWith('ñ', 13)

assert 'abc'.padStart(6) == '   abc' and 'abc'.padEnd(6) == 'abc   '
assert '5'.padStart(3, '0') == '005' and 'abc'.padStart(8, '12') == '12121abc'
assert 'abc'.padEnd(8, '123') == 'abc12312' and 'abc'.padStart(2) == 'abc' and 'abc'.padStart(5, '') == 'abc'
assert 'ñ'.padStart(3, 'ö') == 'ööñ' and 'x'.padEnd(4, 'ab') == 'xaba'

assert '  x \n'.trim() == 'x' and '  x \n'.trimStart() == 'x \n' and '  x \n'.trimEnd() == '  x'
assert 'ab'.repeat(3) == 'ababab' and 'ab'.repeat(0) == '' and ''.repeat(5) == ''
try:
    'ab'.repeat(-1)
    assert False
except ValueError:
    pass

assert s.at(0) == 'H' and s.at(-1) == 'd' and s.at(12) is None and s.at(-13) is None
assert u.at(1) == 'é' and u.at(-1) == '語'
assert s.charAt(0) == 'H' and s.charAt(7) == 'W' and s.charAt(12) == '' and s.charAt(-1) == '' and s.charAt() == 'H'
assert s.charCodeAt(0) == 72 and s.codePointAt(1) == 101 and s.charCodeAt(12) is None and s.codePointAt() == 72
assert u.codePointAt(1) == 233 and u.codePointAt(14) == 0x65E5 and u.charCodeAt(16) == 0x8A9E

assert s.slice(7) == 'World' and s.slice(-5) == 'World' and s.slice(0, 5) == 'Hello' and s.slice(-5, -1) == 'Worl'
assert s.slice(5, 2) == '' and s.slice(100) == '' and s.slice() == s and u.slice(-3) == '日本語' and u.slice(1, 5) == 'éllo'
assert s.substring(7) == 'World' and s.substring(5, 0) == 'Hello' and s.substring(-3, 5) == 'Hello'
assert s.substring(100) == '' and s.substring(2, 100) == 'llo, World' and u.substring(14, 1) == 'éllo wörld ñ '

assert s.toUpperCase() == 'HELLO, WORLD' and s.toLowerCase() == 'hello, world'
assert 'a-b-c'.replaceAll('-', '+') == 'a+b+c' and 'aaa'.replaceAll('a', 'bb') == 'bbbbbb'
assert 'a'.concat('b', 'c') == 'abc' and 'n='.concat(1, True, None) == 'n=1TrueNone' and 'x'.concat() == 'x'
assert 'a'.localeCompare('b') == -1 and 'b'.localeCompare('a') == 1 and 'a'.localeCompare('a') == 0
assert str.fromCharCode(72, 105) == 'Hi' and str.fromCodePoint(0x1F600) == '😀' and str.fromCharCode() == ''
try:
    str.fromCharCode(-1)
    assert False
except ValueError:
    pass

# the JS names are the same functions as their Python counterparts where the semantics agree
assert 'a,b'.split(',') == ['a', 'b'] and 'abc'.includes('') and ''.includes('')
print('ok')
