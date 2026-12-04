# Code that pushes many operand-stack values or creates many temporaries must
# still fit the register VM's 256 registers: large literals are built in
# chunks and dead temporaries are recycled.

N = 1000
src_list = '[' + ', '.join([str(i) for i in range(N)]) + ']'
src_tuple = '(' + ', '.join([str(i) for i in range(N)]) + ',)'
src_set = '{' + ', '.join([str(i) for i in range(N)]) + '}'
src_dict = '{' + ', '.join([str(i) + ': ' + str(i * 2) for i in range(N)]) + '}'

lst = eval(src_list)
assert lst == list(range(N))
tup = eval(src_tuple)
assert type(tup) is tuple and tup == tuple(range(N))
st = eval(src_set)
assert st == set(range(N))
dct = eval(src_dict)
assert len(dct) == N and dct[999] == 1998
assert list(dct.keys()) == list(range(N))   # insertion order kept

# nested large literals, and literals whose items are calls
nested = eval('[' + ', '.join(['[' + str(i) + ', (' + str(i) + ', ' + str(i) + ')]' for i in range(300)]) + ']')
assert nested[299] == [299, (299, 299)]
calls = eval('{' + ', '.join(['str(' + str(i) + '): abs(-' + str(i) + ')' for i in range(300)]) + '}')
assert calls['299'] == 299

# the same inside a function body (lowered with locals)
code = 'def f(x):\n    return [' + ', '.join(['x + ' + str(i) for i in range(400)]) + ']\n'
ns = {}
exec(code, ns)
assert ns['f'](1)[399] == 400

# long straight-line module code: hundreds of statements in one block
lines = []
for i in range(600):
    lines.append('v' + str(i) + ' = ' + str(i) + ' * 2 + len("abc")')
lines.append('result = v0 + v599')
g = {}
exec('\n'.join(lines), g)
assert g['result'] == 3 + (599 * 2 + 3)

# long straight-line function body
body = ['def long_fn():', '    acc = 0']
for i in range(500):
    body.append('    acc = acc + ' + str(i) + ' * (1 + 0)')
body.append('    return acc')
ns = {}
exec('\n'.join(body), ns)
assert ns['long_fn']() == sum(range(500))

print('ok')
