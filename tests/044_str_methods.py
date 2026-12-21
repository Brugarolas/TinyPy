# Python str methods added in the 2026-12 string review, checked against CPython.
s = 'Hello, World'
u = 'héllo wörld ñ 日本語'

# find / rfind / index / rindex with start and end (code point indices)
assert s.find('o') == 4 and s.rfind('o') == 8
assert s.find('o', 5) == 8 and s.find('o', 5, 8) == -1 and s.find('o', -4) == 8
assert s.rfind('o', 0, 8) == 4 and s.rfind('l', 3) == 10
assert s.find('') == 0 and s.find('', 12) == 12 and s.find('', 13) == -1
assert s.rfind('') == 12 and s.rfind('', 3, 5) == 5
assert s.index('World') == 7 and s.rindex('l') == 10
try:
    s.index('xyz')
    assert False
except ValueError:
    pass
assert u.find('ö') == 7 and u.rfind('l') == 9 and u.find('日本') == 14 and u.find('語', 10) == 16
assert u.index('ñ') == 12 and u.find('l', 3, 4) == 3 and u.find('l', 4, 4) == -1

# count with range
assert s.count('l') == 3 and s.count('l', 3) == 2 and s.count('l', 3, 10) == 1
assert s.count('') == 13 and s.count('', 5, 7) == 3 and u.count('') == 18
assert u.count('l') == 3 and u.count('語') == 1

# startswith / endswith with tuples and ranges
assert s.startswith(('Hi', 'He')) and not s.startswith(('x', 'y'))
assert s.startswith('World', 7) and s.endswith('Hello', 0, 5) and not s.endswith('Hello')
assert u.startswith('wörld', 6) and u.endswith(('語', 'x'))

# partition / rpartition
assert s.partition(', ') == ('Hello', ', ', 'World')
assert s.partition('x') == ('Hello, World', '', '')
assert s.rpartition('l') == ('Hello, Wor', 'l', 'd')
assert s.rpartition('x') == ('', '', 'Hello, World')
assert u.partition('ö') == ('héllo w', 'ö', 'rld ñ 日本語')

# split / rsplit with maxsplit
assert 'a,b,c,d'.split(',', 2) == ['a', 'b', 'c,d']
assert 'a,b,c,d'.rsplit(',', 2) == ['a,b', 'c', 'd']
assert 'a,b,c,d'.rsplit(',') == ['a', 'b', 'c', 'd']
assert ' a b  c  '.split(None, 1) == ['a', 'b  c  ']
assert ' a b  c  '.rsplit(None, 1) == [' a b', 'c']
assert ' a b  c  '.rsplit() == ['a', 'b', 'c']
assert '  '.split() == [] and '  '.rsplit() == [] and ''.split(',') == ['']
assert 'a--b--c'.rsplit('--', 1) == ['a--b', 'c']
assert 'x'.split('x') == ['', ''] and 'xx'.rsplit('x') == ['', '', '']
assert '日本語 本'.split() == ['日本語', '本']

# strip family with None and non-ASCII
assert '  x  '.strip(None) == 'x' and '\t\n x \v\f'.strip() == 'x'
assert 'ñññxñ'.strip('ñ') == 'x' and 'ñññxñ'.lstrip('ñ') == 'xñ' and 'ñññxñ'.rstrip('ñ') == 'ñññx'
assert 'abc'.strip('') == 'abc'
assert 'www.example.com'.removeprefix('www.') == 'example.com'
assert 'www.example.com'.removeprefix('http') == 'www.example.com'
assert 'file.py'.removesuffix('.py') == 'file' and 'file.py'.removesuffix('') == 'file.py'

# case
assert 'hello world'.title() == 'Hello World' and "they're bill's".title() == "They'Re Bill'S"
assert 'a1b c'.title() == 'A1B C'
assert 'hELLO'.capitalize() == 'Hello' and ''.capitalize() == ''
assert 'Hello'.swapcase() == 'hELLO' and 'ABC'.casefold() == 'abc'

# predicates (ASCII classes)
assert '123'.isdigit() and not '12a'.isdigit() and not ''.isdigit()
assert 'abc'.isalpha() and 'ñandú'.isalpha() and not 'ab1'.isalpha()
assert 'abc1'.isalnum() and not 'ab c'.isalnum()
assert ' \t\n'.isspace() and not ''.isspace() and not ' a'.isspace()
assert 'ABC'.isupper() and 'A1!'.isupper() and not 'ABc'.isupper() and not '123'.isupper()
assert 'abc'.islower() and 'a1!'.islower() and not 'aBc'.islower() and not ''.islower()
assert 'abc'.isascii() and ''.isascii() and not 'ñ'.isascii()
assert 'abc 123'.isprintable() and not 'a\nb'.isprintable()
assert 'name_1'.isidentifier() and '_'.isidentifier() and not '1name'.isidentifier() and not ''.isidentifier()
assert 'día'.isidentifier() and not 'a-b'.isidentifier()

# padding
assert 'ab'.center(6) == '  ab  ' and 'ab'.center(5) == '  ab ' and 'abc'.center(6) == ' abc  '
assert 'abc'.center(7, '*') == '**abc**' and 'ab'.center(1) == 'ab'
assert 'ñ'.ljust(3, '-') == 'ñ--' and 'ñ'.rjust(3, 'ö') == 'ööñ'
assert '日本'.zfill(5) == '000日本'
assert 'a\tb'.expandtabs() == 'a       b' and 'a\tb'.expandtabs(4) == 'a   b'
assert '\tx\n\ty'.expandtabs(2) == '  x\n  y' and 'ab\tc'.expandtabs(0) == 'abc'

# replace with count, and identity when nothing changes
assert 'aaaa'.replace('a', 'b', 2) == 'bbaa' and 'aaaa'.replace('a', 'b', 0) == 'aaaa'
assert 'abc'.replace('', '-', 2) == '-a-bc' and 'abc'.replace('x', 'y') == 'abc'
t = 'unchanged'
assert t.replace('zzz', 'y') is t and t.strip() is t and t.removeprefix('q') is t

# join fast path and generic path
parts = ['a', 'bb', 'ccc']
assert ''.join(parts) == 'abbccc' and ', '.join(parts) == 'a, bb, ccc' and '-'.join(('x', 'y')) == 'x-y'
assert ''.join([]) == '' and '-'.join(['solo']) == 'solo' and '日'.join(['a', 'b']) == 'a日b'
assert '|'.join(c for c in 'abc') == 'a|b|c'
try:
    ''.join(['a', 1])
    assert False
except TypeError:
    pass

# indexing and slicing on ASCII and non-ASCII text
assert s[0] == 'H' and s[-1] == 'd' and s[7:] == 'World' and s[::2] == 'Hlo ol' and s[::-1] == 'dlroW ,olleH'
assert u[1] == 'é' and u[-1] == '語' and u[6:11] == 'wörld' and u[::3] == 'hlwlñ本' and u[::-1] == '語本日 ñ dlröw olléh'
assert u[14:] == '日本語' and u[-3:] == '日本語' and u[100:] == '' and u[5:2] == ''
assert len(u) == 17 and len(s) == 12 and len('') == 0
try:
    u[17]
    assert False
except IndexError:
    pass

# comparison with embedded NUL and ordering
assert 'a\x00b' > 'a\x00a' and 'a\x00' in 'xa\x00y' and 'ab' < 'abc' and 'b' > 'abc'
assert 'ab' * 3 == 'ababab' and 'ab' * 0 == '' and 'ab' * -1 == ''

print('ok')
